
import argparse
import json
import os
import requests
import sys

def find_trust_anchors():
    """Finds system trust anchors."""
    paths = [
        "/etc/pki/tls/certs/ca-bundle.crt",  # Fedora/RHEL
        "/etc/ssl/certs/ca-certificates.crt",  # Debian/Ubuntu
        "/etc/ssl/ca-bundle.pem", # OpenSUSE
    ]
    for path in paths:
        if os.path.exists(path):
            return {"ca_file": path}
    
    # As a fallback, look for a directory
    dir_paths = [
        "/etc/pki/tls/certs", # Fedora/RHEL
        "/etc/ssl/certs", # Debian/Ubuntu
    ]
    for path in dir_paths:
        if os.path.isdir(path):
            return {"ca_path": path}

    return {}

def get_oidc_config(provider_url):
    """Retrieves OIDC configuration from the well-known endpoint."""
    well_known_url = provider_url.rstrip('/') + '/.well-known/openid-configuration'
    try:
        response = requests.get(well_known_url)
        response.raise_for_status()
        return response.json()
    except requests.exceptions.RequestException as e:
        print(f"Error retrieving OIDC configuration: {e}", file=sys.stderr)
        return None

def get_input(prompt):
    """Gets input from the user."""
    return input(prompt)

def get_yes_no(prompt):
    """Gets a yes/no answer from the user."""
    while True:
        answer = get_input(prompt).lower()
        if answer in ["y", "yes"]:
            return True
        elif answer in ["n", "no"]:
            return False

def validate_client_credentials(token_endpoint, client_id, client_secret):
    """Validates client credentials by attempting to get a token."""
    try:
        response = requests.post(
            token_endpoint,
            data={
                "grant_type": "client_credentials",
                "client_id": client_id,
                "client_secret": client_secret,
            }
        )
        return response.status_code == 200
    except requests.exceptions.RequestException as e:
        print(f"Error validating client credentials: {e}", file=sys.stderr)
        return False

def check_scopes(oidc_config, required_scopes):
    """Checks if the provider supports the required scopes and warns if not."""
    supported_scopes = oidc_config.get("scopes_supported", [])
    for scope in required_scopes:
        if scope not in supported_scopes:
            print(f"Warning: The OIDC provider may not support the '{scope}' scope.", file=sys.stderr)

def interactive_mode():
    """Runs the script in interactive mode."""
    config = {}

    # OAuth2 section
    provider_url = get_input("Enter the OpenID Connect provider URL: ")
    oidc_config = get_oidc_config(provider_url)
    if not oidc_config:
        sys.exit(1)

    check_scopes(oidc_config, ["openid", "profile", "offline_access"])

    config["oauth"] = {
        "device_endpoint": oidc_config.get("device_authorization_endpoint"),
        "token_endpoint": oidc_config.get("token_endpoint"),
        "userinfo_endpoint": oidc_config.get("userinfo_endpoint"),
        "scope": "openid profile preferred_username offline_access",
        "username_attribute": "preferred_username",
        "local_username_suffix": ""
    }
    if get_yes_no("Do you want to configure a client ID and secret? (y/n): "):
        client_id = get_input("Enter the client ID: ")
        client_secret = get_input("Enter the client secret: ")
        
        if validate_client_credentials(oidc_config["token_endpoint"], client_id, client_secret):
            print("Client credentials are valid.")
        else:
            print("Warning: Client credentials could not be validated.", file=sys.stderr)

        config["oauth"]["client"] = {
            "id": client_id,
            "secret": client_secret,
        }
    
    # TLS section
    config["tls"] = find_trust_anchors()

    # LDAP section
    if get_yes_no("Do you want to configure LDAP? (y/n): "):
        config["ldap"] = {
            "host": get_input("Enter the LDAP host: "),
            "basedn": get_input("Enter the LDAP basedn: "),
            "user": get_input("Enter the LDAP user: "),
            "passwd": get_input("Enter the LDAP password: "),
            "filter": get_input("Enter the LDAP filter: "),
            "attr": get_input("Enter the LDAP attribute: ")
        }
    
    # QR section
    if get_yes_no("Do you want to configure QR code generation? (y/n): "):
        config["qr"] = {
            "error_correction_level": int(get_input("Enter the QR error correction level (0-3): "))
        }
        
    # Group section
    if get_yes_no("Do you want to configure group access? (y/n): "):
        config["group"] = {
            "access": get_yes_no("Enable group access? (y/n): "),
            "service_name": get_input("Enter the service name: ")
        }
        
    # Cloud section
    if get_yes_no("Do you want to configure cloud access? (y/n): "):
        config["cloud"] = {
            "endpoint": get_input("Enter the cloud endpoint: "),
            "username": get_input("Enter the cloud username: "),
            "access": get_yes_no("Enable cloud access? (y/n): "),
            "metadata_file": get_input("Enter the metadata file path: ")
        }
    
    # Users section
    if get_yes_no("Do you want to configure user mappings? (y/n): "):
        config["users"] = {}
        if get_yes_no("Do you want to configure bypass users? (y/n): "):
            config["users"]["*bypass*"] = get_input("Enter a comma-separated list of bypass users: ").split(",")
        while get_yes_no("Do you want to add a user mapping? (y/n): "):
            provider_user_id = get_input("Enter the provider user ID: ")
            local_users = get_input("Enter a comma-separated list of local users: ").split(",")
            config["users"][provider_user_id] = local_users

    return config

def main():
    parser = argparse.ArgumentParser(description="Generate a configuration file.")
    parser.add_argument("--provider-url", help="OpenID Connect provider URL.")
    parser.add_argument("--client-id", help="OAuth2 client ID.")
    parser.add_argument("--client-secret", help="OAuth2 client secret.")
    parser.add_argument("-i", "--interactive", action="store_true", help="Run in interactive mode.")
    parser.add_argument("--ldap-host", help="LDAP host.")
    parser.add_argument("--ldap-basedn", help="LDAP basedn.")
    parser.add_argument("--ldap-user", help="LDAP user.")
    parser.add_argument("--ldap-passwd", help="LDAP password.")
    parser.add_argument("--ldap-filter", help="LDAP filter.")
    parser.add_argument("--ldap-attr", help="LDAP attribute.")
    parser.add_argument("--qr-error-correction-level", type=int, help="QR error correction level.")
    parser.add_argument("--group-access", action="store_true", help="Enable group access.")
    parser.add_argument("--group-service-name", help="Group service name.")
    parser.add_argument("--cloud-endpoint", help="Cloud endpoint.")
    parser.add_argument("--cloud-username", help="Cloud username.")
    parser.add_argument("--cloud-access", action="store_true", help="Enable cloud access.")
    parser.add_argument("--cloud-metadata-file", help="Cloud metadata file.")


    args = parser.parse_args()

    config = {}

    if args.interactive:
        config = interactive_mode()
    else:
        if not args.provider_url:
            print("Provider URL is required in batch mode.", file=sys.stderr)
            sys.exit(1)

        oidc_config = get_oidc_config(args.provider_url)
        if not oidc_config:
            sys.exit(1)
        
        check_scopes(oidc_config, ["openid", "profile", "offline_access"])

        config["oauth"] = {
            "device_endpoint": oidc_config.get("device_authorization_endpoint"),
            "token_endpoint": oidc_config.get("token_endpoint"),
            "userinfo_endpoint": oidc_config.get("userinfo_endpoint"),
            "scope": "openid profile preferred_username offline_access",
            "username_attribute": "preferred_username",
            "local_username_suffix": ""
        }
        
        if args.client_id and args.client_secret:
            if not validate_client_credentials(oidc_config["token_endpoint"], args.client_id, args.client_secret):
                print("Warning: Client credentials could not be validated.", file=sys.stderr)

            config["oauth"]["client"] = {
                "id": args.client_id,
                "secret": args.client_secret,
            }
        
        if args.ldap_host:
            config["ldap"] = {
                "host": args.ldap_host,
                "basedn": args.ldap_basedn,
                "user": args.ldap_user,
                "passwd": args.ldap_passwd,
                "filter": args.ldap_filter,
                "attr": args.ldap_attr
            }
            
        if args.qr_error_correction_level:
            config["qr"] = {
                "error_correction_level": args.qr_error_correction_level
            }
        
        if args.group_access:
            config["group"] = {
                "access": args.group_access,
                "service_name": args.group_service_name
            }
            
        if args.cloud_endpoint:
            config["cloud"] = {
                "endpoint": args.cloud_endpoint,
                "username": args.cloud_username,
                "access": args.cloud_access,
                "metadata_file": args.cloud_metadata_file
            }


    config["tls"] = find_trust_anchors()

    print(json.dumps(config, indent=4))


if __name__ == "__main__":
    main()
