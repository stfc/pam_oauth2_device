#include <security/pam_appl.h>
#define PAM_SM_AUTH
#define PAM_SM_ACCOUNT
#include <security/pam_modules.h>

#include <chrono>
#include <sstream>
#include <thread>
#include <vector>
#include <iterator>
#include <iostream>
#include <iomanip>
#include <string>
//#include <regex>
#include <cstdio>
#include <fstream>
#include <filesystem>
#include <nlohmann/json.hpp>

#include "include/config.hpp"
#include "include/metadata.hpp"
#include "include/ldapquery.h"
#include "include/nayuki/QrCode.hpp"
#include "include/pam_oauth2_curl.hpp"
#include "include/pam_oauth2_excpt.hpp"
#include "include/pam_oauth2_log.hpp"
#include "pam_oauth2_device.hpp"


using json = nlohmann::json;

// Legacy (and current default) install path
constexpr char const *config_path1 = "/etc/pam_oauth2_device/config.json";
// Less intrusive install path
constexpr char const *config_path2 = "/usr/local/etc/pam_oauth2_device/config.json";


//! Function to parse the PAM args (as supplied in the PAM config), updating our config

/*! \param config the config structure which will be filled with what we find
 * \param flags if PAM_SILENT is set, suppress logging after the parse is successful
 * \param argc usual count of arguments
 * \param argv usual arguments array
 * \param logger reference to the logger for any issues found along the way
 * \return true if all went well
 */
bool parse_args(Config &config, int flags, int argc, const char **argv, pam_oauth2_log &logger);

// Magic string for 'users' section to define local users for whom we bypass the module (eg root)
static const std::string magic_bypass("*bypass*");

//! Check if we are to bypass the pam_sm_* call for a given local_user
/*! \param config Configuration data
 *  \param log Logging service
 *  \param local_user local user id as a C string
 *  \return true if local_user is found in bypass table, meaning the user is ignored by this module
 */
bool bypass(Config const &config, pam_oauth2_log &log, char const *local_user);

//! Translate from C++'s log level (as defined in pam_oauth2_log) to a C one used by LDAP
enum ldap_loglevel_t ldap_log_level(pam_oauth2_log::log_level_t);



void Userinfo::add_group(const std::string &group)
{
    // there doesn't seem to be an insert for sorted sequences? anyway, it's not hugely important here
    groups_.push_back(group);
    std::sort(groups_.begin(), groups_.end());
}

void Userinfo::set_groups(const std::vector<std::string> &groups)
{
    groups_ = groups;    // copies vector and strings
    std::sort(groups_.begin(), groups_.end());
}


bool Userinfo::is_member(const std::string &group) const
{
    return std::binary_search(groups_.cbegin(), groups_.cend(), group);
}


bool Userinfo::intersects(std::vector<std::string>::const_iterator beg, std::vector<std::string>::const_iterator end) const
{
    if(!std::is_sorted(beg, end))
        throw "Cannot happen IYWHQ";
    std::vector<std::string> target;
    // Intersection is tidier but needs both its entries to be sorted
    std::set_intersection(groups_.cbegin(), groups_.cend(), beg, end,
			  std::back_insert_iterator(target));

    return !target.empty();

}


std::string getQr(const char *text, const int ecc = 0, const int border = 1)
{
    qrcodegen::QrCode::Ecc error_correction_level;
    switch (ecc)
    {
    case 1:
        error_correction_level = qrcodegen::QrCode::Ecc::MEDIUM;
        break;
    case 2:
        error_correction_level = qrcodegen::QrCode::Ecc::HIGH;
        break;
    default:
        error_correction_level = qrcodegen::QrCode::Ecc::LOW;
        break;
    }
    qrcodegen::QrCode qr = qrcodegen::QrCode::encodeText(
        text, error_correction_level);

    std::ostringstream oss;
    int i, j, size, top, bottom;
    size = qr.getSize();
    for (j = -border; j < size + border; j += 2)
    {
        for (i = -border; i < size + border; ++i)
        {
            top = qr.getModule(i, j);
            bottom = qr.getModule(i, j + 1);
            if (top && bottom)
            {
                oss << " ";
            }
            else if (top && !bottom)
            {
                oss << "\u2584";
            }
            else if (!top && bottom)
            {
                oss << "\u2580";
            }
            else
            {
                oss << "\u2588";
            }
        }

        oss << std::endl;
    }
    return oss.str();
}


std::string DeviceAuthResponse::get_prompt(const int qr_ecc = 0)
{
    bool complete_url = !verification_uri_complete.empty();
    std::ostringstream prompt;
    prompt << "Visit the following URL to Authenticate\n-----------------\n"
           << (complete_url ? verification_uri_complete : verification_uri)
           << "\n-----------------\n";
    if (!complete_url)
    {
        prompt << "With code " << user_code
               << "\n-----------------\n";
    }

    if (qr_ecc >= 0) {
        prompt << "Or scan the QR code to authenticate with a mobile device"
               << "\n"
               << "\n"
               << getQr((complete_url ? verification_uri_complete : verification_uri).c_str(), qr_ecc)
               << "\n";
    }
    prompt << "Hit enter when you have authenticated.";
    if(expires_at.has_value())
    {
        std::time_t ex_at = std::chrono::system_clock::to_time_t(expires_at.value());
        std::time_t now = std::chrono::system_clock::to_time_t((std::chrono::system_clock::now()));
        prompt << "  You have until "
               << std::put_time(std::localtime(&ex_at), "%F %T")
               << " to finish authenticating\n";
        // In case the server is in a different time zone
        prompt << "(Server time is " <<  std::put_time(std::localtime((&now)), "%F %T") << ")\n";
    }
    return prompt.str();
}


DeviceAuthResponse
make_authorization_request(const Config &config,
                           pam_oauth2_log &logger)
{
    pam_oauth2_curl curl(config);
    pam_oauth2_curl::params params;
    DeviceAuthResponse response;
    curl.add_params(params, "client_id", config.client_id);
    curl.add_params(params, "scope", config.scope);
    std::string result{curl.call(config, config.device_endpoint, params)};
    constexpr int rfc8628_minimum_interval = 5;
    constexpr std::chrono::seconds rfc8628_minimum_interval_chrono{rfc8628_minimum_interval};

    try
    {
        puts(result.c_str());
        logger.log(pam_oauth2_log::log_level_t::DEBUG, "Response to authorization request: %s\n", result.c_str());
        auto data = json::parse(result);
        response.user_code = data.at("user_code");
        response.device_code = data.at("device_code");
        response.verification_uri = data.at("verification_uri");
        if(data.find("expires_in") != data.end())
        {
            int seconds = data.at("expires_in");
            response.expires_at = std::chrono::system_clock::now() \
                + std::chrono::seconds(std::max(seconds, rfc8628_minimum_interval));
        }
        else
        {
            response.expires_at = std::nullopt;
        }

        response.interval = rfc8628_minimum_interval_chrono;
	if (data.find("interval") != data.end())
        {
		int interval = data.at("interval");
		if(interval >= rfc8628_minimum_interval)
		    response.interval = std::chrono::seconds(interval);
	}
        if (data.find("verification_uri_complete") != data.end())
        {
            response.verification_uri_complete = data.at("verification_uri_complete");
        }
    }
    catch (json::exception &e)
    {
        throw ResponseError("AuzReq: Couldn't parse auz response from server");
    }
    return response;
}

std::string
poll_for_token(Config const &config,
               pam_oauth2_log& logger, DeviceAuthResponse const &device_auth_response)
{
    json data;
    std::string token;

    pam_oauth2_curl curl(config);

    pam_oauth2_curl::params params;
    curl.add_params(params, "grant_type", "urn:ietf:params:oauth:grant-type:device_code");
    curl.add_params(params, "device_code", device_auth_response.device_code);

    std::chrono::seconds interval = device_auth_response.interval;
    std::chrono::time_point<std::chrono::system_clock> timeout = \
        device_auth_response.expires_at.has_value() ? device_auth_response.expires_at.value() : std::chrono::system_clock::now()+std::chrono::seconds(600);

    while (timeout > std::chrono::system_clock::now())
    {
        constexpr auto rfc8628_minimum_interval_incr = std::chrono::seconds(5);

        std::this_thread::sleep_for(interval);

	std::string result{curl.call(config, config.token_endpoint, params)};

	try
        {
	    logger.log(pam_oauth2_log::log_level_t::DEBUG, "Response from token poll: %s", result.c_str());
            data = json::parse(result);
	    // See RFC 8628 section 3.5
            if (data["error"].empty())
            {
                token = data.at("access_token");
                return token;
            }
            else if (data["error"] == "authorization_pending")
            {
                // Do nothing
            }
            else if (data["error"] == "slow_down")
            {
                interval += rfc8628_minimum_interval_incr;
            }
            else if (data["error"] == "unauthorized")
            {
		// DEBUG has already logged this (above), but in this case we do want to log what the server said
		if(logger.log_level() != pam_oauth2_log::log_level_t::DEBUG)
		    logger.log(pam_oauth2_log::log_level_t::WARN, "Response from token poll: %s", result.c_str());
                throw ResponseError("Server denied authorisation");
            }
            else
            {
                std::string msg{"Token response: unknown server error: "};
                msg += data.at("error");
                throw ResponseError(msg.c_str());
            }
        }
        catch (json::exception &e)
        {
            std::string msg{"Token response: could not parse server response: "};
            msg += e.what();
            throw ResponseError(msg.c_str());
        }
    } // now() < timeout
    throw TimeoutError("Timeout waiting for token");
}



Userinfo
get_userinfo(const Config &config,
             pam_oauth2_log &logger,
             std::string const &token)
{
    pam_oauth2_curl curl(config);

    std::string result{curl.call(config, config.userinfo_endpoint, pam_oauth2_curl::credential(token))};
    try
    {
	// we do an extra if since the c_str could be expensive
	if(logger.log_level() == pam_oauth2_log::log_level_t::DEBUG)
	    logger.log(pam_oauth2_log::log_level_t::DEBUG, "Userinfo token: %s", result.c_str());
        auto const data = json::parse(result);
	auto const the_end = data.end();
        if(data.find("error") != the_end)
        {
            std::string error{"(missing description)"};
            if(data.find("error_description") != the_end)
                error = data.at("error_description");
            logger.log(pam_oauth2_log::log_level_t::ERR, "UserInfo error: %s", error.c_str());
            throw ResponseError("Authentication failure");
        }
	if(data.find("sub") == the_end || data.find("name") == the_end)
	    throw "userinfo lacks 'sub' or 'name'";
	if(data.find(config.username_attribute) == the_end)
	    throw "username_attribute not found in userinfo object";
        Userinfo ui(data.at("sub"), data.at(config.username_attribute), data.at("name"));
	if(data.find("groups") != the_end)
	    ui.set_groups( data.at("groups").get<std::vector<std::string>>() );
        return ui;
    }
    catch (json::exception &e)
    {
        throw ResponseError("Userinfo: could not parse server response");
    }
    throw "Cannot happen QPAIJ";
}

void show_prompt(pam_handle_t *pamh,
                 int qr_error_correction_level,
                 DeviceAuthResponse *device_auth_response)
{
    int pam_err;
    char *response;
    struct pam_conv *conv;
    struct pam_message msg;
    const struct pam_message *msgp;
    struct pam_response *resp;
    std::string prompt;

    pam_err = pam_get_item(pamh, PAM_CONV, (const void **)&conv);
    if (pam_err != PAM_SUCCESS)
        throw PamError("Prompt: failed to get PAM_CONV");
    prompt = device_auth_response->get_prompt(qr_error_correction_level);
    msg.msg_style = PAM_PROMPT_ECHO_OFF;
    msg.msg = prompt.c_str();
    msgp = &msg;
    response = nullptr;
    pam_err = (*conv->conv)(1, &msgp, &resp, conv->appdata_ptr);
    if (resp != nullptr)
    {
        if (pam_err == PAM_SUCCESS)
        {
            response = resp->resp;
        }
        else
        {
            free(resp->resp);
        }
        free(resp);
    }
    if (response)
    {
        free(response);
        response = nullptr;
    }
}

bool is_authorized(Config const &config,
                   pam_oauth2_log &logger,
                   std::string const &username_local,
                   Userinfo const &userinfo,
                   char const *metadata_path = nullptr)
{
    Metadata metadata;

    // utility username check used by cloud_access and group_access
    auto check_username = [&config](std::string const &remote, std::string local) -> bool
    {
	local += config.local_username_suffix;
	return remote == local;
    };

    // Try and see if any IAM groups the user is a part of are also linked to the OpenStack project this VM is a part of
    if (config.cloud_access && check_username(config.cloud_username, username_local))
    {
        try
        {
            // The default path for the metadata file (containing project_id) was hardcoded into previous versions
	    // TODO no longer needed
            constexpr const char *legacy_metadata_path = "/mnt/context/openstack/latest/meta_data.json";
            if(!metadata_path) {
                if(config.metadata_file.empty()) {
		    logger.log(pam_oauth2_log::log_level_t::WARN, "using hardwired legacy metadata (configure \"metadata_file\" in the \"cloud\" section in config)");
		    metadata_path = legacy_metadata_path;
		} else {
                    metadata_path = config.metadata_file.c_str();
                }
            }
            metadata.load( metadata_path );
        }
        catch (json::exception &e)
        {
            // An exception means it's probably safer to not allow access
            throw ConfigError("Is_Auz/cloud: Failed to parse project_id in config:cloud.metadata_file");
        }

	pam_oauth2_curl curl(config);

	std::string url{config.cloud_endpoint};
	url.append("/");
	url.append(metadata.project_id);

	// Call with empty credential
	std::string result{curl.call(config, url, pam_oauth2_curl::credential())};
        try
        {
	    // Extra if in case c_str is expensive -
	    if(logger.log_level() == pam_oauth2_log::log_level_t::DEBUG)
		logger.log(pam_oauth2_log::log_level_t::DEBUG, "%s", result.c_str());
            auto data = json::parse(result);
            std::vector<std::string> groups = data.at("groups").get<std::vector<std::string>>();
            std::sort(groups.begin(), groups.end());

	    // If server's view of groups overlaps with the user's groups (userinfo.groups already sorted)
	    if(userinfo.intersects(groups.cbegin(), groups.cend()))
	    {
		logger.log(pam_oauth2_log::log_level_t::INFO, "cloud access: %s is authorised\n", username_local.c_str());
	        return true;
	    }
        }
        catch (json::exception &e)
        {
            throw ResponseError("Is_Auz/cloud: failed to parse allowed groups from server");
        }
    }

    // Try to authorize against group name in userinfo
    if ( config.group_access \
	 && check_username(userinfo.username(), username_local) \
	 && userinfo.is_member(config.group_service_name) )
    {
	logger.log(pam_oauth2_log::log_level_t::INFO, "group access: %s is authorised\n", username_local.c_str());
	return true;
    }

    // Try to authorize against local config, looking for the remote username...
    std::map<std::string,std::set<std::string>>::const_iterator local = config.usermap.find(userinfo.username());
    // if present, check if it contains the local username(s)
    if(local != config.usermap.cend())
    {
        std::string u{username_local};
        if( local->second.find(u) != local->second.cend() )
        {
	    logger.log(pam_oauth2_log::log_level_t::INFO, "usermap: %s is authorised\n", username_local.c_str());
            return true;
        }
    }

    // Try to authorize against LDAP
    if (!config.ldap_host.empty())
    {
	std::string uname = userinfo.username();
	const char *username_remote = uname.c_str();
	int scope = ldap_scope_value(config.ldap_scope.c_str());
	if(scope < -1) {
	    throw ConfigError("Failed to parse LDAP scope");
	}

	size_t filter_length = config.ldap_filter.length() + strlen(username_remote) + 1;
        char *filter = new char[filter_length];
        snprintf(filter, filter_length, config.ldap_filter.c_str(), username_remote);
        int rc = ldap_check_attr(logger.get_pam_handle(), ldap_log_level(logger.log_level()),
				 config.ldap_host.c_str(), config.ldap_basedn.c_str(), scope,
                                 config.ldap_user.c_str(), config.ldap_passwd.c_str(),
                                 filter, config.ldap_attr.c_str(), username_local.c_str());
        delete[] filter;
        if (rc == LDAPQUERY_TRUE) {
	    logger.log(pam_oauth2_log::log_level_t::INFO, "ldap: %s is authorised", username_remote);
            return true;
        }
    }

    logger.log(pam_oauth2_log::log_level_t::INFO, "is_authorized: %s is not authorised\n", username_local.c_str());
    return false;
}


/* expected hook */
PAM_EXTERN int pam_sm_setcred(pam_handle_t *pamh, int flags, int argc, const char **argv)
{
    char const *local_user;
    if (pam_get_user(pamh, &local_user, "Username: ") != PAM_SUCCESS)
	return PAM_CRED_INSUFFICIENT;
    Config config;
    pam_oauth2_log logger(pamh, pam_oauth2_log::log_level_t::INFO);

    if(!parse_args(config, flags, argc, argv, logger))
	return PAM_SYSTEM_ERR;
    if(bypass(config, logger, local_user))
	return PAM_IGNORE;

    return PAM_SUCCESS;
}

/* expected hook */
PAM_EXTERN int pam_sm_acct_mgmt(pam_handle_t *pamh, int flags, int argc, const char **argv)
{
    char const *local_user;
    if (pam_get_user(pamh, &local_user, "Username: ") != PAM_SUCCESS)
	return PAM_CRED_INSUFFICIENT;
    Config config;
    pam_oauth2_log logger(pamh, pam_oauth2_log::log_level_t::INFO);

    if(!parse_args(config, flags, argc, argv, logger))
	return PAM_SYSTEM_ERR;
    if(bypass(config, logger, local_user))
	return PAM_IGNORE;

    return PAM_SUCCESS;
}

/* expected hook, custom logic */
PAM_EXTERN int pam_sm_authenticate(pam_handle_t *pamh, int flags, int argc, const char **argv)
{
    const char *username_local;
    std::string token;
    Config config;
    // Current default log level is INFO
    pam_oauth2_log logger(pamh, pam_oauth2_log::log_level_t::INFO);

    if(!parse_args(config, flags, argc, argv, logger))
	return PAM_AUTH_ERR;

    try
    {
        if (pam_get_user(pamh, &username_local, "Username: ") != PAM_SUCCESS)
            throw PamError("PAM_AUTH: could not get local username");

	if(bypass(config, logger, username_local))
	    return PAM_IGNORE;

        DeviceAuthResponse device_auth_response = make_authorization_request(
	        config,
	        logger);
        show_prompt(pamh, config.qr_error_correction_level, &device_auth_response);
        poll_for_token(config, logger, device_auth_response);
        Userinfo ui{get_userinfo(config, logger, token)};
	if (is_authorized(config, logger, username_local, ui)) {
	    logger.log(pam_oauth2_log::log_level_t::INFO, "%s is authorised", username_local);
	    return PAM_SUCCESS;
	} else {
            logger.log(pam_oauth2_log::log_level_t::INFO, "%s is unauthorised", username_local);
            return PAM_MAXTRIES;
        }
    }
    catch(BaseError const &e)
    {
	logger.log(e);
	return e.pam_error();
    }
    catch(std::exception const &e)
    {
        logger.log(pam_oauth2_log::log_level_t::ERR, "Caught system exception (this is bad)");
        logger.log(pam_oauth2_log::log_level_t::ERR, "%s", e.what());
        return PAM_SYSTEM_ERR;
    }
    // plain string exceptions are thrown by UserInfo
    catch(char const *msg)
    {
        logger.log(pam_oauth2_log::log_level_t::ERR, "Authentication error - maybe missing scopes: %s", msg);
        return PAM_MAXTRIES;
    }
    return PAM_AUTH_ERR;
}



bool
parse_args(Config &config, [[maybe_unused]] int flags, int argc, const char **argv, pam_oauth2_log &logger)
{
    try
    {
        // TODO reallow override in argv?
	// The newer path should be picked over the legacy one
    	const std::array<char const *, 2> files{ config_path2, config_path1 };
    	// As we are now on C++17, we can use the filesystem in std
	auto const filename = std::find_if(files.cbegin(), files.cend(),
		[](auto const file) -> bool
		{
			std::filesystem::path f(file);
			auto stats = std::filesystem::status(f);
			return std::filesystem::exists(stats);
		});
	if(filename == files.cend())
	{
		logger.log(pam_oauth2_log::log_level_t::ERR, "Could not find config file '%s'", config_path2);
		return false;
	}

    	// if a file exists but is not readable, it is an error; we don't try the next one
    	config.load(*filename);
    }
    catch (json::exception &e)
    {
	logger.log(pam_oauth2_log::log_level_t::ERR, "Failed to load config:");
	logger.log(pam_oauth2_log::log_level_t::ERR, "%s", e.what());
	return false;
    }

    if(config.client_debug)
    {
	logger.set_log_level(pam_oauth2_log::log_level_t::DEBUG);
	logger.log(pam_oauth2_log::log_level_t::DEBUG, "config enabled debug");
    }
    // FIXME make smarter: For now we just look for "debug" as it is a common argument to PAM modules
    // TODO Note the config file can also assert debug for now
    for(int i = 1; i < argc; ++i)
        if(!strcasecmp(argv[i], "debug"))
        {
            config.client_debug = true;
            logger.set_log_level(pam_oauth2_log::log_level_t::DEBUG);
	    logger.log(pam_oauth2_log::log_level_t::DEBUG, "pam config enabled debug");
        }

    if(flags & PAM_SILENT)
        logger.set_log_level(pam_oauth2_log::log_level_t::OFF);

    return true;
}



bool
bypass(Config const &config, pam_oauth2_log &logger, char const *local_user)
{
    // check whether any specific user should be bypassed
    auto const bypass = config.usermap.find(magic_bypass);
    if(bypass != config.usermap.cend()) {
	std::string local(local_user);
	// *bypass is a pair of string, set-of-local-usernames
	if(bypass->second.find(local) != bypass->second.cend()) {
	    logger.log(pam_oauth2_log::log_level_t::INFO, "bypass %s", local_user);
	    return true;
	}
    }

    if(config.ldap_host.empty() && config.ldap_preauth.empty())
	return false;
    int scope = ldap_scope_value(config.ldap_scope.c_str());
    if(scope < -1)
	throw ConfigError("Failed to interpret LDAP scope");

    // Since %s gets substituted we don't actually need the +1, nitpicking fans
    size_t len = config.ldap_preauth.size() + strlen(local_user) + 1;
    char *query = new char[len];
    if(!query)
    {
	// if we're out of memory, we're probably in trouble
	logger.log(pam_oauth2_log::log_level_t::ERR, "bypass failed malloc");
	throw std::bad_alloc();
    }

    // .c_str() is noexcept from C++11 onwards
    snprintf(query, len, config.ldap_preauth.c_str(), local_user);

    logger.log(pam_oauth2_log::log_level_t::DEBUG, "LDAP preauth query \"%s\"", query);
    int rc = ldap_bool_query(logger.get_pam_handle(), ldap_log_level(logger.log_level()),
			     config.ldap_host.c_str(), config.ldap_basedn.c_str(), scope,
			     config.ldap_user.c_str(), config.ldap_passwd.c_str(), query);
    switch(rc)
    {
	case LDAPQUERY_FALSE:
	    logger.log(pam_oauth2_log::log_level_t::INFO, "Bypass false for %s", local_user);
	    return false;
	case LDAPQUERY_TRUE:
	    logger.log(pam_oauth2_log::log_level_t::INFO, "Bypass true for %s", local_user);
	    return true;
	case LDAPQUERY_ERROR:
	    logger.log(pam_oauth2_log::log_level_t::ERR, "bypass LDAP error");
	    return false;
	default:
	    throw "cannot happen UQYDA";
    }
}



enum ldap_loglevel_t
ldap_log_level(pam_oauth2_log::log_level_t log)
{
    switch(log)
    {
    case pam_oauth2_log::log_level_t::DEBUG:
	return LDAP_LOGLEVEL_DEBUG;
    case pam_oauth2_log::log_level_t::INFO:
	return LDAP_LOGLEVEL_INFO;
    case pam_oauth2_log::log_level_t::WARN:
	return LDAP_LOGLEVEL_WARN;
    case pam_oauth2_log::log_level_t::ERR:
	return LDAP_LOGLEVEL_ERR;
    case pam_oauth2_log::log_level_t::OFF:
	return LDAP_LOGLEVEL_OFF;
    }
    throw "cannot happen ATQND";
}

