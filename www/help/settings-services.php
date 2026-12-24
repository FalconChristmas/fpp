<h3>Services and Kiosk</h3>
<p>Enables background services that let other devices reach files on this FPP, and optionally a local HDMI kiosk.</p>

<h4>OS Services (5 checkboxes)</h4>
<ul>
    <li><b>Enable rsync</b> (checkbox) — Starts the rsync daemon so other FPP systems can copy sequences/media/OS files to and from this device via <i>MultiSync</i> and <i>File Copy</i>. Enable it on the <b>other</b> FPP: the one you copy files to, or the one you restore from.</li>
    <li><b>Enable Samba/CIFS</b> (checkbox, Advanced) — Starts Samba (<code>smbd</code>/<code>nmbd</code>) for Windows file sharing to browse this device as a network share.</li>
    <li><b>Enable FTP</b> (checkbox, Advanced) — Starts vsftpd for FTP file access.</li>
    <li><b>Enable Local MQTT Broker</b> (checkbox, Advanced) — Starts a Mosquitto broker on localhost:1883 using the <code>fpp</code> user’s credentials. Use it when you want this FPP itself to act as the broker rather than an external host.</li>
    <li><b>Let other websites read the API</b> (checkbox, Advanced) — Sends CORS headers on <code>/api</code>, so a web page served from somewhere else (a dashboard on another computer) can read this player's API from the browser. Every web site you visit can then read it too, including the cape serial number and the settings, unless a UI password is set. Off by default. FPP's own pages, other FPP players, xLights and apps that are not web pages never need it. Takes effect immediately.</li>
</ul>

<h4>Kiosk Mode (Raspberry Pi, Advanced)</h4>
<ul>
    <li><b>Kiosk Start URL</b> (text, pii) — URL shown on the Pi’s HDMI output when kiosk is active. Default = main FPP page (<code>http://localhost/</code>). Example: Big Buttons plugin at <code>http://localhost/plugin.php?_menu=status&amp;plugin=fpp-BigButtons&amp;page=bigbuttons.php&amp;nopage=1</code>.</li>
    <li><b>Kiosk Screen DPMS Timeout</b> (number, 0–600 seconds) — Seconds until the HDMI display is powered off via DPMS. Any touch wakes it.</li>
    <li><b>Rotate Kiosk if using Raspberry Pi Touch Display 2</b> (checkbox, Raspberry Pi) — Rotates the Touch Display 2 (5-inch or 7-inch) to landscape, touchscreen included. The panel is found automatically on whichever DSI connector it is plugged into. Takes effect after a reboot.</li>
    <li><b>Enable Kiosk / Disable Kiosk</b> (button) — Installing enables Chrome + supporting packages (~400–470 MB) on the HDMI port so a keyboard/mouse on the Pi’s USB can configure FPP locally. Disabling restores normal Player mode. Both show a progress dialog and set the <i>Reboot Required</i> flag when done.</li>
</ul>
