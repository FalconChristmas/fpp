<h3>Network Configuration</h3>

<h4>Interface Settings</h4>
<p><b>Interface</b> — On a standard Raspberry Pi this will be <code>eth0</code> (wired Ethernet) and, if a WiFi adapter is present, <code>wlan0</code> (wireless). Other platforms may show differently named interfaces such as <code>eth1</code> or tethering interfaces. Select the interface you wish to configure from the dropdown.</p>

<p><b>Interface Mode</b> — <b>Static</b> is a fixed address you assign; it must be unique on the network — duplicate IPs cause conflicts and will confuse both devices. <b>DHCP</b> is an address automatically assigned by your router; as long as the router keeps the lease the address usually stays the same, but it can change after a router reset or lease expiry. In DHCP mode the next two fields (IP Address and Netmask) are supplied by the router and cannot be set manually.</p>

<p><b>IP Address</b> — In Static mode enter the desired address as four decimal sections separated by periods (e.g. <code>192.168.0.26</code>). You do not need leading zeros, but all four sections are required.</p>

<p><b>Netmask</b> — In Static mode this is typically <code>255.255.255.0</code> for most home networks. If your network is unusual, use the netmask your network administrator provided.</p>

<p><b>Update Interface</b> — Saves the current interface configuration to the on-device network storage (historically the flash drive). A <b>Restart Network</b> button will then appear; you can try restarting the network in place, but finishing your Interface <b>and</b> DNS settings first and then <b>Rebooting</b> from the main Status page is the most reliable, as some drivers only pick up changes after a reboot.</p>

<div class="callout callout-warning"><b>NOTE:</b> If you configure both eth0 and wlan0, they should not be on the same subnet. A common split is eth0 on a dedicated show LAN (e.g. <code>192.168.1.100</code>) and wlan0 on your home LAN via DHCP or a different Static subnet. The player has one <b>Default Gateway</b> for all its interfaces, described below.</div>

<h4>Gateway Configuration</h4>

<p><b>Default Gateway</b> — The router this player uses to reach the Internet (for updates, time, or remote access). It is one setting for the whole player, used by the interfaces in Static mode. On most home networks it is the router’s own address, usually ending in <code>.1</code> or <code>.254</code> (e.g. <code>192.168.0.1</code>), and it must be on the same subnet as one of the player’s interfaces. If unsure, check the network properties of a laptop or desktop on the same network.</p>

<p>Leave it blank if an interface in DHCP mode provides the Internet connection, such as wlan0 on your home LAN with eth0 on a Static show LAN: the router supplies the gateway for that interface. When every interface uses DHCP the field is disabled.</p>

<p><b>Update Gateway</b> — Saves the gateway. Like the interface settings, it takes effect when the network restarts or the player reboots.</p>

<h4>DNS Settings</h4>

<p><b>HostName</b> — A short, single-word name for this FPP (8 letters or fewer, alphanumeric plus hyphens, no symbols or spaces) and must be unique on your network. FPP uses it to discover peers and lets you reach the player as <code>http://hostname.local</code> in your browser. Common examples are <code>FPP1</code>, <code>FPP2</code>, <code>FPPM</code>, <code>FPPS1</code>, etc.</p>
<p><b>Save</b> — Writes the hostname change to the device’s persistent configuration.</p>

<p><b>DNS Server Mode</b> — <b>Manual</b> (enter your own) or <b>DHCP</b> (use the servers DHCP provides).</p>

<p><b>DNS Server 1</b> — In Manual mode, enter a DNS address in the same <code>###.###.###.###</code> format — most often your router’s IP, or a public server such as <code>8.8.8.8</code> (Google).</p>

<p><b>DNS Server 2</b> — Optional secondary in the same format, used if the first is unavailable.</p>

<p><b>Update DNS</b> — Saves the DNS server settings (nothing is written if they have not changed). They take effect when the network restarts, so the same <b>Restart Network</b> prompt as <b>Update Interface</b> appears; restart the network then, or reboot later.</p>

<h4>WiFi Configuration</h4>

<p><b>WiFi password (PSK)</b> and <b>Backup WiFi password</b> — An 8-63 character passphrase, or the 64 hex digit key that some routers show instead (a WPA3-only network needs the passphrase). For an open network, one with no password, leave it empty (picking an open network from the scan list clears it). A saved password is never shown again; the field stays empty and reads <i>Saved - leave blank to keep</i>. Leave it blank to keep the saved password, or type a new one to replace it. If you change the network name (SSID) and leave the password blank, the saved password is cleared, which is what an open network needs.</p>

<p><b>WIFI Regulatory Domain</b> — The country this player is operating in. It controls which WiFi frequencies and channels the adapter is allowed to use, so set it to where the player actually is. <i>Reboot required.</i></p>

<p><b>WiFi Antenna</b> (Compute Module 4 and 5 only) — Chooses between the antenna printed on the module (<b>Internal</b>, the default) and an aerial plugged into the module’s U.FL socket (<b>External</b>). An external aerial helps when the module sits in a metal or tightly packed enclosure. <b>External turns the onboard antenna off completely</b>, so only choose it with an aerial connected, or WiFi will have almost no range. FPP writes <code>dtparam=ant2</code> into a managed block in <code>/boot/firmware/config.txt</code>, limited to <code>[cm4]</code>/<code>[cm5]</code>. This setting is hidden on boards without a selectable antenna. <i>Reboot required.</i></p>

<p><b>Reboot If USB WiFi Adapter Fails</b> — Some USB WiFi adapters lose their USB connection while booting, so the interface appears but never connects. When FPP sees USB errors and no other connection has an address, it reboots to recover. It gives up after two tries, so it can never get stuck in a reboot loop.</p>

<h4>Tethering Settings</h4>

<p><b>Tethering Mode</b> — Turns this FPP into its own WiFi network for field configuration. It creates an access point with a passphrase and assigns addresses to clients; the tethered interface should not also have a separate Gateway beyond the tether subnet.</p>

<p><b>Tethering Interface</b> — The WiFi adapter used for the access point.</p>

<p><b>Use hostname as tether SSID</b> — On by default for new installs, and for installs still using <code>FPP</code> or their own host name as the tether SSID. It stays off if you already set a different SSID, so changing the host name will not overwrite it. When enabled, the <b>Tethering SSID</b> is set to this player's host name, with anything from the first dot onward removed (so <code>FPP.local</code> becomes <code>FPP</code>), and the SSID field is greyed out. Changing the host name updates the SSID automatically. Uncheck this to use a custom SSID instead.</p>

<p><b>Tethering SSID</b> and <b>Tethering Pre Shared Key (PSK)</b> — The network name and passphrase a client uses to join the hotspot. The SSID can only be edited when "Use hostname as tether SSID" is off; the PSK defaults to <code>Christmas</code>.</p>

<h4>Extra topics shown on this page</h4>
<ul>
    <li><b>Tethering / Access Point</b> (when supported) — Turns this FPP into its own WiFi network for field configuration. It creates an SSID/passphrase and assigns addresses to clients. <b>Tethering Mode</b> chooses when: <b>Enabled</b> always runs the access point, <b>Disabled</b> never does, and <b>If no connection</b> (the default) starts it only when FPP has no network at all — no address on any interface and no cable plugged in — and its WiFi network, if one is set up, didn't connect. In that last mode FPP keeps looking for the WiFi network while the access point is up, about once a minute, without dropping the access point to look. When the network is back in range (a router that took longer to start than the player, or that restarted) FPP leaves the access point and joins it. It doesn't switch while a phone or other device is connected to the access point, and if joining fails (a changed password, say) it goes back to the access point and waits longer before each new try, up to 30 minutes.</li>
    <li><b>Advanced Interface knobs</b> — Routing metrics, IP forwarding/NAT, and DHCP server settings appear under Advanced when the UI level permits. Leave them at defaults unless your network design requires them; they control packet forwarding between interfaces and whether this FPP hands out addresses to other devices.</li>
</ul>

<p><b>Tip:</b> After changing interfaces, the gateway and DNS, apply <b>Update Interface</b>, <b>Update Gateway</b> and <b>Update DNS</b> one at a time, then use the Status page <b>Reboot</b> for the cleanest transition. Verify new addresses in the header’s <b>IPs</b> display and by pinging the new hostname.</p>
