#!/bin/bash
##############################################################################
# Some internal setup
PATH="/sbin:/bin:/usr/sbin:/usr/bin"

BINDIR=$(cd $(dirname $0) && pwd)

. ${BINDIR}/common
. ${BINDIR}/functions

#############################################################################

# Path to your local CSP JSON override file
JSON_FILE=$MEDIADIR"/config/csp_allowed_domains.json"

# Default key values hard-coded to include in all configs, in the order the
# header lists them.  A case statement rather than an associative array:
# macOS's /bin/bash is 3.2, which has none, and there every key collapsed
# into one directive named "0".
DEFAULT_KEYS="default-src connect-src object-src img-src script-src style-src font-src"
default_value() {
    case "$1" in
    default-src) echo "'self'" ;;
    # No ipapi.co or ipwho.is here on purpose: the timezone/geolocation lookup
    # is fetched by api/geoip (see api/controllers/geoip.php) and handed back
    # from this device, so on every normal page the browser never contacts them and
    # never needed the allowance.  The generated header is rebuilt at every
    # boot, so removing this needs no upgrade/ step of its own.
    #
    # The exception is the pages with the location "Lookup" buttons, where a
    # player with no route to the internet cannot do the lookup at all; they get
    # the allowance through a <LocationMatch> block below, and only there.
    connect-src) echo "'self' https://raw.githubusercontent.com https://kulplights.com https://www.kulplights.com https://hansonelectronics.com.au https://www.hansonelectronics.com.au https://wiredwatts.com https://www.wiredwatts.com https://fppstats.falconchristmas.com https://api.falconplayer.com https://crashes.falconplayer.com https://api.github.com" ;;
    object-src) echo "'none' " ;;
    # PayPal was here only for a 1x1 tracking pixel in the donate form, which is
    # gone. The donate button is an inline SVG and the donate action is a plain
    # form POST, so no PayPal image is loaded and nothing needs to be allowed.
    img-src) echo "'self' blob: data:" ;;
    # api.falconplayer.com was here for one <script> on the Cape Info page, whose
    # only job was to define a global so the page could tell whether the browser
    # could reach the signing API. That is now a no-cors fetch against the same
    # host, which needs connect-src (where it already is) and executes nothing --
    # so the UI no longer runs third-party code, and this allowance is dead.
    script-src) echo "'self' 'unsafe-inline' 'unsafe-eval'" ;;
    style-src) echo "'self' 'unsafe-inline'" ;;
    # Local-only on purpose.  FPP controllers are often
    # on isolated show networks with no route to the internet anyway, where an
    # external font is a hang waiting to time out rather than a font.
    font-src) echo "'self' data:" ;;
    esac
}

# local JSON template content
    json_struct_content='{
      "default-src": [],
      "img-src": [],
      "script-src": [],
      "style-src": [],
      "connect-src": [],
      "object-src": [],
      "font-src": []
    }'

# Generate local CSP JSON override file if NOT exists
if [ ! -f $JSON_FILE ]; then
    # Write JSON template content to file
    echo "$json_struct_content" > $JSON_FILE
fi

# Function to check if a key exists in the JSON file
key_exists() {
    key=$1
    jq --arg key "$key" 'has($key)' $JSON_FILE
}

# Function to check if a domain exists under a specific key in the JSON file
domain_exists() {
    key=$1
    domain=$2
    jq --arg key "$key" --arg domain "$domain" '(.[$key] // []) | index($domain)' $JSON_FILE
}

# Function to add a domain to the JSON file
add_domain() {
    key=$1
    domain=$2
    if [ $(key_exists "$key") = true ] && [ $(domain_exists "$key" "$domain") = null ]; then
        jq --arg key "$key" --arg domain "$domain" '(.[$key] // []) |= . + [$domain]' $JSON_FILE > tmp.json && mv tmp.json $JSON_FILE
        echo "Domain '$domain' added under '$key'."
    else
        echo "Domain '$domain' already exists under '$key' or key doesn't exist."
    fi
}

# Function to remove a domain from the JSON file
remove_domain() {
    key=$1
    domain=$2
    if [ $(key_exists "$key") = true ] && [ $(domain_exists "$key" "$domain") != null ]; then
        jq --arg key "$key" --arg domain "$domain" '(.[$key] // []) |= map(select(. != $domain))' $JSON_FILE > tmp.json && mv tmp.json $JSON_FILE
        echo "Domain '$domain' removed from '$key'."
    else
        echo "Domain '$domain' doesn't exist under '$key' or key doesn't exist."
    fi
}

# Function to detect Cape Domains from cape config
detectCapeDomains() {
    if [ ! -f $MEDIADIR/tmp/cape-info.json ]; then
        return
    fi

    cape_json_data=$(cat $MEDIADIR/tmp/cape-info.json)

    # Extract base URLs
    header_cape_image_url=$(echo "$cape_json_data" | jq -r '.header_cape_image // empty' | sed -E 's|(https?://[^/]*).*|\1|')
    vendor_image_url=$(echo "$cape_json_data" | jq -r '.vendor.image // empty' | sed -E 's|(https?://[^/]*).*|\1|')
    vendor_url=$(echo "$cape_json_data" | jq -r '.vendor.url // empty' | sed -E 's|(https?://[^/]*).*|\1|')
    vendor_landing_page_url=$(echo "$cape_json_data" | jq -r '.vendor.landingPage // empty' | sed -E 's|(https?://[^/]*).*|\1|')

    # Combine URLs and remove duplicates
    urls=("$header_cape_image_url" "$vendor_image_url" "$vendor_url" "$vendor_landing_page_url")
    distinct_urls=($(printf "%s\n" "${urls[@]}" | sort -u))

    # Output the distinct URLs
    echo "${distinct_urls[@]}"
}

# Origins of the EEPROM vendor lists (cape-info.php's downloadable EEPROM
# dropdown).  The list of vendors lives in fpp-data and changes without an FPP
# release, so the index is cached by /api/cape/eeprom/vendors whenever the box
# can reach it and read from there.  Each origin is emitted in both its bare
# and www. form: a vendor list that 301-redirects between the two is fetched by
# the browser only if the redirect target is allowed too (seen with a vendor
# whose index URL is www. and whose site redirects to the bare domain).
detectEEPROMVendorDomains() {
    if [ ! -f $MEDIADIR/tmp/eepromVendors.json ]; then
        return
    fi
    local origins
    origins=$(jq -r '.vendors | (if type == "object" then to_entries | map(.value) else . end) | .[] | .url // empty' $MEDIADIR/tmp/eepromVendors.json 2>/dev/null | sed -En 's|^(https?://[^/]*).*|\1|p')
    local out=()
    local o host scheme
    for o in $origins; do
        scheme="${o%%://*}"
        host="${o#*://}"
        out+=("$o")
        # Pair bare and www. forms only for a plain two-label host (or its www.
        # form); a deeper host like raw.githubusercontent.com has no www. twin.
        if [[ "$host" == www.* ]]; then
            out+=("$scheme://${host#www.}")
        elif [[ "$host" =~ ^[^.]+\.[^.]+$ ]]; then
            out+=("$scheme://www.$host")
        fi
    done
    printf "%s\n" "${out[@]}" | sort -u | tr '\n' ' '
}

# The device's IPv4 addresses, one per line.  hostname -I is Linux's; macOS
# has no -I, so read them from ifconfig there.
local_ipv4_addresses() {
  { hostname -I 2>/dev/null || ifconfig 2>/dev/null | awk '/inet /{print $2}'; } | tr ' ' '\n' | grep -E '^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$'
}

# Function to detect all IPv4 /24 subnets related to the interfaces the device is using
detect_systems_subnets() {
  ip_addresses=$(local_ipv4_addresses)
  for ip in $ip_addresses; do
    subnet=$(echo $ip | awk -F. '{print "'http://" $1 "." $2 "." $3 ".*'"}')
    echo $subnet
  done
}

# Function to detect local WebSocket origins for all interfaces
# Allows ws:// connections on any port for each local IPv4 address,
# so that plugins and FPP services can use WebSockets without
# individual CSP entries per port.
detect_local_websocket_origins() {
  ip_addresses=$(local_ipv4_addresses)
  for ip in $ip_addresses; do
    echo "ws://${ip}:*"
  done
  echo "ws://localhost:*"
  echo "ws://127.0.0.1:*"
}

# Function to detect the domain name of the device
detect_systems_domainname() {
  domain_name=$(hostname -d)
  if [ -z "$domain_name" ]; then
    #no domain name set
    return
  else
    echo "http://*.$domain_name"
  fi
}

#function to retrieve IPs from fppd discovered multisync devices
extract_fppd_multisync_ips() {
  fppd_json_data=$(curl -s "http://localhost/api/fppd/multiSyncSystems")

# Print each system
echo "$fppd_json_data" | jq -c '.systems[]' | while read -r system; do
  ip=$(echo "$system" | jq -r '.address')
  type=$(echo "$system" | jq -r '.type')

      case $type in
      "ESPixelStick-ESP8266")
        echo "ws://$ip"
        ;;
      *)
        echo "http://$ip"
        ;;
    esac
done
}

#function to extract multisync IPs from settings file
# Function to extract IPv4 addresses from a file
extract_multisync_ips() {
  file_path="$MEDIADIR/settings"
  multisync_ips=$(grep -E "MultiSyncRemotes|MultiSyncExtraRemotes" "$file_path" | grep -Eo '([0-9]{1,3}\.){3}[0-9]{1,3}' | sort -u)
  for ip in $multisync_ips; do
    echo "http://$ip"
  done
}

# Remove bare IP-literal "http://<ip>" entries from connect-src in the override
# JSON.  Older versions of the backup page appended every known remote's IP here
# so the browser could make cross-origin requests to those remotes; on large
# sites this bloated the CSP header without bound (and could not express IPv6
# remotes).  The backup page now proxies through the local API instead (see
# ProxyBackupToRemote() in www/api/controllers/backups.php), so these entries are
# obsolete.  Pruning them on every regenerate lets existing installs self-heal.
# Non-IP domains (e.g. plugin domains a user added) are left untouched.
prune_remote_ip_entries() {
    [ -f "$JSON_FILE" ] || return
    # The IPv6 alternatives allow an optional "%zone" scope id (e.g. fe80::1%wlan0)
    # so link-local literals written by old builds get pruned too; without this the
    # bare "%w"/"%e" survives into the Apache Header directive, where mod_headers
    # reads it as an invalid format specifier and refuses to start (see issue #2729).
    jq '
      ."connect-src" = ((."connect-src" // [])
        | map(select(
            test("^http://(\\[[0-9a-fA-F:]+(%[0-9a-zA-Z]+)?\\]|[0-9]{1,3}(\\.[0-9]{1,3}){3}|[0-9a-fA-F]*:[0-9a-fA-F:]+(%[0-9a-zA-Z]+)?)(:[0-9]+)?/?$") | not
          )))
    ' "$JSON_FILE" > "${JSON_FILE}.tmp" 2>/dev/null && mv "${JSON_FILE}.tmp" "$JSON_FILE" || rm -f "${JSON_FILE}.tmp"
}

# Function to generate the CSP header
generate_csp() {
    # Drop obsolete per-remote IP entries before building the header.
    prune_remote_ip_entries

    # Hosts found on this device, added to the defaults and the override file.
    extra_img=""
    extra_connect=""

    # Detect cape domains and add them to img-src and connect-src
    cape_domains=$(detectCapeDomains)
    if [ -n "$cape_domains" ]; then
        extra_img="$extra_img $cape_domains"
        extra_connect="$extra_connect $cape_domains"
    fi

    # EEPROM vendor list hosts (browser-side fallback fetch in cape-info.php)
    eeprom_domains=$(detectEEPROMVendorDomains)
    if [ -n "$eeprom_domains" ]; then
        extra_connect="$extra_connect $eeprom_domains"
    fi

    # Allow WebSocket connections to all local interfaces (any port)
    local_ws_origins=$(detect_local_websocket_origins)
    if [ -n "$local_ws_origins" ]; then
        extra_connect="$extra_connect $local_ws_origins"
    fi

    # Detect FPPD Discovered MultiSync Hosts to trust
    #fppd_multisync_ips=$(extract_fppd_multisync_ips)
    #if [ -n "$fppd_multisync_ips" ]; then
    #    extra_connect="$extra_connect $fppd_multisync_ips"
    #fi

    # Detect MultiSync (Hard coded) Hosts to trust
    #multisync_ips=$(extract_multisync_ips)
    #if [ -n "$multisync_ips" ]; then
    #    extra_connect="$extra_connect $multisync_ips"
    #fi
    #extra_connect="* $extra_connect"

    # Detect domain of local device
    #local_domain=$(detect_systems_domainname)
    #if [ -n "$local_domain" ]; then
    #    extra_connect="$extra_connect $local_domain"
    #fi

    # Combine the defaults, the override file and the hosts above into the
    # header.  jq does the combining so the script needs no associative arrays,
    # which macOS's bash 3.2 lacks.  Values from the override file are taken
    # verbatim, since CSP keywords and hashes ('wasm-unsafe-eval', 'sha256-...')
    # carry quotes that must reach the header.  Directives keep DEFAULT_KEYS'
    # order, followed by any others the override file adds.
    #
    # Any token that would break the Apache directive is dropped. mod_headers
    # reads '%' as the start of a format specifier and '"' terminates the
    # directive value, so a single malformed entry (e.g. an IPv6 link-local
    # literal like http://fe80::1%wlan0) prevents Apache from starting at all.
    # Sanitizing here keeps the CSP subsystem fail-safe regardless of how a bad
    # value got into the JSON (see issue #2729).
    # An override file jq can't read still gets the defaults, as before.
    overrides=$(jq -c 'if type == "object" then . else {} end' "$JSON_FILE" 2>/dev/null) || overrides='{}'
    [ -n "$overrides" ] || overrides='{}'
    defaults=$(for key in $DEFAULT_KEYS; do printf '%s\t%s\n' "$key" "$(default_value "$key")"; done)
    CSP_HEADER=$(jq -r --arg defaults "$defaults" --arg img "$extra_img" --arg connect "$extra_connect" '
        def words: [splits("[ \t\n]+")] | map(select(length > 0));
        ($defaults | split("\n") | map(select(length > 0) | split("\t") | {key: .[0], value: (.[1] | words)})) as $base
        | reduce (to_entries[] | {key, value: (.value | if type == "array" then map(tostring) | join(" ") elif type == "string" then . else "" end | words)}) as $e
            ($base;
             if any(.[]; .key == $e.key) then map(if .key == $e.key then .value += $e.value else . end)
             else . + [$e] end)
        | map(if .key == "img-src" then .value += ($img | words)
              elif .key == "connect-src" then .value += ($connect | words)
              else . end)
        | map(.value |= (map(select(test("[%\"]") | not)) | unique))
        | map(([.key] + .value) | join(" "))
        | join("; ")
    ' <<< "$overrides")
    if [ -z "$CSP_HEADER" ]; then
        # No jq (macOS before 15 ships none): keep the policy already written
        # rather than replace it with an empty one.
        echo "CSP header not generated: jq failed or is missing." >&2
        return 1
    fi
    # echo "Final CSP_HEADER: $CSP_HEADER"

    # The pages carrying the location "Lookup" buttons are the only ones allowed
    # to reach a geolocation service from the browser, and only because the
    # alternative is worse.
    #
    # The lookup normally runs on the player (api/geoip), which discloses only
    # the player's address and needs nothing here.  But a player on an isolated
    # show network has no route out, and the fallback -- deriving coordinates
    # from the browser's time zone via tzdata's zone.tab -- puts them at the
    # zone's reference city.  Measured against real places that is 30 to 80
    # minutes of sunset error (Minot ND against the America/Chicago reference
    # is 80), and latitude and longitude exist here to schedule shows at
    # sunset.  Wrong by an hour is not a usable answer.
    #
    # So on those pages only, the browser may ask directly.  It is scoped rather
    # than added to the global connect-src: every other page keeps the tighter
    # policy, and the allowance disappears with the page.
    #
    # Both pages that draw the buttons are listed.  settings-localization.php is
    # the fragment that actually contains them, but it is loaded INTO
    # settings.php, and a fetch is governed by the policy of the document that
    # made it -- so settings.php is the one that has to carry the allowance.  It
    # is named too, for a direct visit.
    #
    # Every service in GeoIPProviders (api/controllers/geoip.php, www/js/fpp.js)
    # has to be listed: the second exists for when the first is rate limiting.
    CSP_HEADER_LOOKUP=$(echo "$CSP_HEADER" | sed 's|\(connect-src [^;]*\)|\1 https://ipapi.co https://ipwho.is|')

    cat <<EOL > $FPPDIR/etc/apache2.csp
<IfModule mod_headers.c>
    Header set Content-Security-Policy "$CSP_HEADER"
    <LocationMatch "^/(initialSetup|settings|settings-localization)\.php\$">
        Header set Content-Security-Policy "$CSP_HEADER_LOOKUP"
    </LocationMatch>
</IfModule>
EOL
    echo "CSP header generated."
}

# Function to echo current JSON settings
echo_current_settings() {
    jq . $JSON_FILE
}

# Parse arguments
case "$1" in
    add)
        add_domain "$2" "$3"
        generate_csp
        gracefullyReloadApacheConf
        ;;
    remove)
        remove_domain "$2" "$3"
        generate_csp
        gracefullyReloadApacheConf
        ;;
    show)
        echo_current_settings
        ;;
    regenerate)
        generate_csp
        gracefullyReloadApacheConf
        ;;
    regenerate-norestart)
        generate_csp
        ;;        
    *)
        echo "Usage: $0 {add|remove} key domain"
        echo "Possible Keys are: 'default-src','connect-src', 'img-src','script-src','style-src','object-src'"
        echo "To view current config:"
        echo "Usage: $0 {show}"
        echo "To regenerate current config without making changes:"
        echo "Usage: $0 {regenerate}"
        exit 1
        ;;
esac
