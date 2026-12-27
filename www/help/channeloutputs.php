<h3>Channel Outputs</h3>
<p>Channel Outputs tell FPP where to send the light data it plays. Each output is a block of channels that is sent to a specific controller or piece of hardware. Add an output group, choose its type, set which FPP channels it covers, and save. The page has several tabs — <b>E1.31 / DDP</b> for network controllers, <b>Pixel Strings</b> for directly attached pixels, <b>PWM</b> for dimmers, <b>LED Panels</b> for HUB75 matrices, and <b>Add Output Group</b> to create a new group.</p>

<h4>How the page works</h4>
<ul>
    <li><b>Tabs</b> — E1.31/DDP, Strings, PWM and LED Panels each show only outputs of that family. The active tab is highlighted; the content below matches the tab. The page opens on the tab that matches the detected cape — a pixel cape opens on its Pixel Strings tab, a panel-only cape (OctoPlus, PocketScroller) on its LED Panels tab. With no cape detected, it opens on E1.31/DDP.</li>
    <li><b>Add Output Group</b> (plus icon, top right of tabs) — Creates a new output group. You then pick its type from the dropdown that appears.</li>
    <li><b>Enable</b> (per-output checkbox) — When unchecked the output is kept in the config but not sent. Useful for testing.</li>
    <li><b>Start Channel</b> and <b>Channel Count</b> — Which FPP channels this output drives. Start is the first channel number (1-based). Count is how many consecutive channels are sent. The end channel is calculated and shown to help you avoid overlaps.</li>
    <li><b>Type-specific fields</b> — Universes, IP addresses, serial ports, panel sizes, color orders, etc. Each type shows only its own fields. Tooltips (help icon) explain each field.</li>
    <li><b>Save</b> (green) — Writes <code>api/configfile/channeloutputs.json</code> (path from <code>settings['channelOutputsJSON']</code>) and shows a growl. Validation checks for overlapping channels and missing required fields before saving.</li>
    <li><b>Clone / Delete</b> — Duplicate a selected output to quickly make a similar one, or remove it. You must still Save after.</li>
    <li><b>Clone String</b> (Pixel Strings tab) — Copies the selected string's settings down (or up) onto the following ports, renumbering the description and stepping the start channel on for each copy. The button only appears once you click a string row to select it. It offers the number of ports left to fill as the default; enter a negative number to clone upwards. Ports belonging to an expansion set to <i>None</i> are hidden and are not counted or written to. Save afterwards as usual.</li>
    <li><b>Monitor</b> (E1.31 / DDP tab, per output) — Checks that the controller is reachable. FPP pings it every 15 seconds; if it stops answering, and does not answer a web request either, FPP stops sending to it and shows a warning naming it, then starts sending again as soon as it answers. Some controllers never answer ping: turn Monitor off for those, or they are dropped as unreachable while working fine. Multicast and broadcast outputs have no single controller to check, so it does not apply to them.</li>
    <li><b>Source Interface</b> (E1.31 / DDP tab) — The network port that E1.31 multicast and sync, Art-Net broadcast, Art-Net sent from the ArtNet port (<i>ArtNet - Unicast/ArtNet Port</i>) and ArtSync go out of. These packets are sent from that port's address, so set it to the port your controllers are on: on the wrong port they go out with an address the controllers can't answer, or not at all. It only appears when one of those is in use; plain unicast outputs follow the network's routing and don't need it.</li>
    <li><b>ArtSync</b> (E1.31 / DDP tab, Advanced) — When ticked, FPP broadcasts an Art-Net ArtSync packet after each frame it sends to Art-Net outputs. A controller that supports ArtSync then holds each universe it receives and shows them all together when the sync arrives, so the whole frame changes at once. The packet goes to every device on the network, not only your controllers, so leave this off when more than one player (another FPP, or xLights) sends Art-Net on the same network: a controller can show a frame when another player's sync arrives. Off by default, as in xLights. It does not affect E1.31, whose sync is set per output with a Sync Universe, or DDP.</li>
    <li><b>Save</b> (E1.31 / DDP tab) — Stays greyed out until the page has loaded the saved universes, so the empty table shown while it loads can't be saved over them. If they can't be loaded, an error is shown and Save stays off until you reload the page. With no universes saved yet, Save is available as soon as the page has loaded. An active unicast output needs an IP address or host name: without one its box turns red and nothing is saved. Enter it, or untick <b>Active</b> if the output isn't in use.</li>
    <li><b>Save</b> (Pixel Strings tab) — Stays greyed out until the page has loaded the saved string configuration, so the empty table shown while it loads can't be saved over it. <b>Revert</b> greys it out again while it reloads. If the configuration can't be loaded, an error is shown and Save stays off; click Revert to try again. With no string configuration saved yet, the defaults shown are the starting point and Save is available as soon as the page has loaded.</li>
    <li><b>Save</b> (PWM tab) — Stays greyed out until the page has loaded the saved PWM configuration, so the blank ports shown while it loads can't be saved over it. <b>Revert</b> greys it out again while it reloads. If the configuration can't be loaded, an error is shown and Save stays off; click Revert to try again. With no PWM configuration saved yet, Save is available as soon as the page has loaded.</li>
    <li><b>Save</b> (Other output group tabs) — Stays greyed out until the page has loaded the saved outputs, and so does <b>Add Output Group</b>, so a group can't be added and saved over them while they load. If they can't be loaded, an error is shown and both stay off until you reload the page. With no outputs saved yet, Save is available as soon as the page has loaded.</li>
    <li><b>Testing</b> (Pixel Strings tab) — Plays a test pattern on the strings: <i>Port Number</i> lights as many white pixels as the port's number, <i>Pixel Count</i> shows blocks of ten so you can count pixels, and the fades fade the strings up and down in one color. Choose <i>Off</i> to stop. The test only lights pixels that have a pixel count set.</li>
    <li><b>Test</b> column (Pixel Strings tab, last column) — Tick ports to limit <b>Testing</b> to just those ports; the other ports keep showing whatever is playing. The box in the header ticks or clears every port on screen. Choosing a Testing pattern with no port ticked ticks every port, so the boxes always show which ports are lit. Ticking or unticking while a test runs changes which ports are lit straight away without restarting the pattern, and unticking the last port leaves nothing lit. This is a handy way to find which prop is on which port: give the ports a pixel count, then test them one at a time. The ticks are not saved with the configuration, and they follow a test started from another browser.</li>
    <li><b>F2</b> (Pixel Strings tab) — Sets the start channel of the string after the selected one so it follows straight on, then selects that string; press it repeatedly to chain the start channels down the ports. Click a string row to select it first. On this tab it replaces F2's usual jump to the Settings page.</li>
</ul>

<h4>Output types — what they do and when to use them</h4>
<p>The descriptions and wiring tables below are the reference for directly attached hardware. For cape-based pixels, the cape itself determines the exact pinout — the tables show the underlying GPIO mapping FPP uses when no cape overrides it.</p>

<p><b>E1.31</b> — The E1.31 output can drive up to 512 universes over the Pi v2 B's ethernet network interface at 50ms timing or 128 universes on the original A/B/B+. BeagleBone output should be similar to the Pi v2 B.</p>

<p><b>DMX Open</b> — The DMX Open output can send DMX data out generic FTDI-based USB to RS485 dongles. Other RS485 dongles may work if they support setting arbitrary bit rates. Support should include the following dongles: Entec Open DMX, LOR, and D-Light along with generic FTDI-based USB to RS485 adapters.</p>

<p><b>LOR Enhanced</b> — Drives Light-O-Rama pixel controllers (Pixie, PixCon16) on an enhanced LOR network through a USB to RS485 adapter, at 500k or 1 Mbps. Each <b>Unit</b> row is one LOR unit ID: <b>Pixels</b> is how many pixels it carries (up to 170), <b>LOR Start Pix</b> is the first pixel on the unit they go to, and <b>Start Ch</b> is where the unit's data starts within this output (1 is the output's Start Channel). A Pixie port set for 340 pixels takes two unit IDs, so add a row for each. The output's channel count follows the units — it runs to the last pixel of the unit that reaches furthest — so it is not edited directly. Only pixels that changed are sent each frame, with unchanged pixels refreshed in the background, so the pixel counts shown next to each speed — which assume every pixel changes every frame at 40fps — are a floor, not a limit.</p>

<p><b>DMX Pro</b> — The DMX Pro output can send DMX data out Entec-Pro compatible dongles. This should include the following dongles: Entec-Pro, Lynx USB dongle w/ DMX firmware, DIYC RPM, DMXking.com, and DIYblinky.com. If the dongle works using xLights DMX Pro output, it should work in the Falcon Player.</p>

<p><b>RGBMatrix</b> — The RGBMatrix output can drive up to 36 of the HUB75 style 32x16 RGB LED Panels. These panels may be wired directly to the Pi's GPIO header or an adapter board may be used to handle the wiring. The RGBMatrix output uses librgbmatrix from Henner Zeller's rpi-rgb-led-matrix git repository to drive HUB75 panels connected to a Raspberry Pi. If you wish to make your own board or manually connect a panel, the wiring pinout is available at <a href='https://github.com/hzeller/rpi-rgb-led-matrix/blob/master/wiring.md'>https://github.com/hzeller/rpi-rgb-led-matrix/blob/master/wiring.md</a>.</p>

<p><b>PWM Register Profile</b> (LED Panels, BeagleBone capes) — Some HUB75 panels use a driver chip that does its own PWM (FM6373 / DP32019B, ICND1065L, SM16380SH). Those chips have to be sent a block of configuration registers before they will light, and the correct values depend on the panel's row driver IC and pixel pitch as well as its scan rate — not just on the chip. FPP carries one captured profile per chip, so a panel built around a different row driver can stay completely dark even though everything else is set correctly. If that happens, this field lets you supply the right register values instead.</p>

<p>The field only appears once <b>LED Panel Type</b> is set to one of those three chips, and shows <i>Built-in default</i> until you import something. Click <b>Import…</b> for two ways to supply a profile:</p>
<ul>
    <li><b>Catalog file</b> — Load a <code>.profiles</code> capture catalog. The file is read in your browser and is not uploaded or stored on the player. The dropdown then lists the profiles it contains, with those captured at your panel's scan rate grouped first; each is labelled with the chip, row driver and pitch it was captured from. Pick one and click <b>Apply Selected</b>. Catalogs for these chips can hold several hundred entries, so working down the ones matching your scan rate is the practical approach.</li>
    <li><b>Paste</b> — Paste a single profile, either a whole catalog line or just its <code>slot|R-words|G-words|B-words</code> payload, and click <b>Apply Pasted</b>. Use this when a supplier sends you one profile rather than a catalog.</li>
</ul>
<p>Applying a profile only stages it — <b>Save</b> writes it into the output config and restarts the output. The chosen values are stored in the configuration itself, so they survive a backup and restore without the catalog file. <b>Use Built-in</b> removes the imported profile and goes back to FPP's own table. A profile whose three colour lists are not all the same length is rejected, and fppd falls back to the built-in table (with a warning in the log) rather than half-applying it.</p>

<p><b>PWM Register Upload</b> (LED Panels, BeagleBone capes) — Also alongside the register profile. Before a PWM chip will accept its configuration registers it has to see a specific pattern of LAT (latch) pulses, and a chip that does not recognise the pattern ignores the registers entirely — in which case changing the register profile has no effect at all, which is the symptom to watch for. FPP sends three LAT bursts followed by the register words, and these fields set the lengths, all counted in data clocks:</p>
<ul>
    <li><b>vsync</b> — The first burst. Default 3.</li>
    <li><b>mid</b> — A second burst that only some chips in the family expect. Default 11; set it to <b>0</b> to skip it entirely.</li>
    <li><b>pre</b> — The burst immediately before the register words. Default 14.</li>
    <li><b>spacer</b> — The LAT-low gap after each burst and after each register word. Default 8; <b>0</b> emits no gap, which is what the reference implementation for these chips does.</li>
</ul>
<p>Leave them blank for FPP's defaults (3 / 11 / 14 / 8). Published captures show these varying per chip and per burst, so if a panel refuses its registers — profile changes making no difference is the clue — this is worth sweeping before trying more profiles.</p>

<p><b>PWM OE Timing</b> (LED Panels, BeagleBone capes) — Appears alongside the register profile, for the FM6373 / DP32019B, ICND1065L and SM16380SH. These panels are advanced one display row at a time by a pulse on the OE line, and a chip that does not see a pulse it likes simply never lights. The reference implementation for these chips measures both pulses in <b>DCLK periods</b> rather than in time, so the same units are used here and its published values can be entered directly.</p>
<ul>
    <li><b>OE pulse</b> — Width of the per-row pulse, in DCLK periods. The reference default is 4.</li>
    <li><b>opener</b> — Width of the single longer pulse sent when the scan restarts, in DCLK periods. The reference default is 12.</li>
    <li><b>row period</b> — How long each row is held, in microseconds.</li>
</ul>
<p>Leave a field blank to keep what FPP has always emitted for this family (a 600ns pulse, a 2&micro;s opener and a 20&micro;s row period), which is what existing panels are running. A DCLK period is about 194ns with 16 outputs and 109ns with 8, so the converted value depends on the cape as well as the number entered; the resulting pulse widths are logged at startup. If a panel stays dark with a correct register profile, widening the OE pulse is the usual next thing to try.</p>

<p><b>FM6353 and ICND2153</b> — These two chips take five fixed configuration registers rather than a sequence, and no capture catalog exists for them, so for these panel types the <b>PWM Register Profile</b> field only offers <b>Paste</b>. Enter the register words as <code>R|G|B</code>: for each colour, 4 or 5 hex words in register order, separated by commas. Registers 1&ndash;4 are what a receiving card's software (LEDVision, for example) shows; a fifth word is optional and keeps FPP's built-in value when left out. Register 1 carries the scan count, and FPP always sets that from the panel's scan rate, so it does not have to match. For example: <code>4770,7fb2,4207,0040|4770,73b2,4207,0040|4770,5fb2,4207,0040</code>. The PWM Register Upload and PWM OE Timing fields do not apply to these chips and are hidden.</p>

<p><b>PWM GCLK Pulses</b> (LED Panels, BeagleBone capes, FM6353 and ICND2153 only) — These chips are moved from one display row to the next by counting pulses on the GCLK line, and a panel that expects a different count shows only some rows, or none. <b>first row</b> is the number of pulses in the first row after the scan restarts; <b>each row</b> is the number for every row after that. Both default to 138; leave them blank to keep that. Values run from 1 to 255.</p>

<p><b>Note:</b> vendor receiving-card files (NovaStar <code>.rcfgx</code>, ColorLight <code>.rcvbp</code>, Linsn <code>.RCG</code>) cannot be used here. Those files identify the driver chip and scan settings but do not contain the register values themselves — the receiving card holds its own table for each chip, the same way FPP does.</p>

<p><b>Panel Addressing Type</b> (LED Panels) — How the panel selects which of its rows is lit. Most panels decode a row number from their A–E address lines, which is <b>Standard</b>. The others are for panels built differently:</p>
<ul>
    <li><b>Direct Row Select</b> — Each address line enables one row on its own, instead of the lines together forming a row number.</li>
    <li><b>ABC-Addressed Panels</b> — The row drivers are shift registers: A is their clock and C their data, and B is not used. FPP clocks one bit per panel row every time the row changes, so panels that chain a separate row driver for each band of rows are covered too. Set <b>Panel Interleave</b> to match the panel as well — these panels often need a non-zero interleave.</li>
    <li><b>AB-Addressed Panels</b> and <b>ABC Shift + DE Direct</b> — Other shift-register row drivers, clocked on A with data on B. Offered on PocketBeagle2 panel capes only.</li>
</ul>
<p>On the Raspberry Pi the list comes from the rpi-rgb-led-matrix library. A panel that needs ABC addressing but is left on Standard typically lights every pixel on several rows at once, in groups a few rows apart, and changing the interleave makes no difference to that.</p>

<p><b>Pixelnet Open</b> — The Pixelnet Open output can send Pixelnet data (one 4096-channel universe) out generic FTDI-based USB to RS485 dongles.</p>

<p><b>Pixelnet Lynx</b> — The Pixelnet Lynx output can send Pixelnet data (one 4096-channel universe) out the Lynx USB dongle w/ Pixelnet firmware.</p>

<p><b>Renard</b> — The Renard output can drive up to 4584 channels at the highest speeds using standard USB to serial dongles.</p>

<p><b>SPI-WS2801</b> — The SPI-WS2801 output can drive one string of WS2801 pixels directly off the Raspberry Pi's SPI port. The data, clock, and ground lines attach directly to the Pi while power for the pixels is injected from another source.</p>
<p>
<center>
<b>SPI-WS2801 Output Connections</b><br>
<table border='1' cellpadding='4' cellspacing='1'>
<tr><th>WS2801 Function</th><th>Raspberry Pi</th></tr>
<tr><td>Clock</td><td>Pin 23 - SCLK</td></tr>
<tr><td>Data</td><td>Pin 19 - MOSI</td></tr>
<tr><td>Ground</td><td>Pin 25 - GND</td></tr>
<tr><td>Pixel Power</td><td>Not Connected to Pi</td></tr>
</table>
</center>
</p>

<p><b>PiHat</b> — The PiHat output can drive two independent strings of WS281x pixels directly off the Raspberry Pi's GPIO ports. The data and ground lines attach directly to the Pi while power for the pixels is injected from another source. These strings are driven by the <b>DPIPixels</b> output described below. <b>NOTE: This replaces the older RPIWS281X output, which required the onboard audio on the Pi to be disabled. Existing RPIWS281X configurations are migrated automatically and the onboard audio now continues to work.</b></p>
<p>
<center>
<b>PiHat Output Connections</b><br>
<table border='1' cellpadding='4' cellspacing='1'>
<tr><th>WS281x Function</th><th>Raspberry Pi</th></tr>
<tr><td>Data String #1</td><td>Pin 12 - GPIO18</td></tr>
<tr><td>Data String #2</td><td>Pin 35 - GPIO19 (Only on 40-pin Pi's)</td></tr>
<tr><td>Ground</td><td>Pin 25 - GND</td></tr>
<tr><td>Pixel Power</td><td>Not Connected to Pi</td></tr>
</table>
</center>
</p>

<p><b>spixels</b> — The spixels output can drive 16 independent strings of WS2801, APA102, LPD6803, or LPD8806 pixels directly off the Raspberry Pi's GPIO ports by emulating SPI outputs in software. The data and ground lines attach directly to the Pi while power for the pixels is injected from another source.</b></p>
<p>
<center>
<b>spixels Output Connections</b><br>
<table border='1' cellpadding='4' cellspacing='1'>
<tr><th>WS2801/APA102/LPD Function</th><th>Raspberry Pi</th></tr>
<tr><td>Data String #1</td><td>Pin 12 - GPIO18</td></tr>
<tr><td>Data String #2</td><td>Pin 16 - GPIO23</td></tr>
<tr><td>Data String #3</td><td>Pin 15 - GPIO22</td></tr>
<tr><td>Data String #4</td><td>Pin 29 - GPIO5</td></tr>
<tr><td>Data String #5</td><td>Pin 32 - GPIO12</td></tr>
<tr><td>Data String #6</td><td>Pin 36 - GPIO16</td></tr>
<tr><td>Data String #7</td><td>Pin 35 - GPIO19</td></tr>
<tr><td>Data String #8</td><td>Pin 40 - GPIO21</td></tr>
<tr><td>Data String #9</td><td>Pin 7 - GPIO4</td></tr>
<tr><td>Data String #10</td><td>Pin 11 - GPIO17</td></tr>
<tr><td>Data String #11</td><td>Pin 18 - GPIO24</td></tr>
<tr><td>Data String #12</td><td>Pin 22 - GPIO25</td></tr>
<tr><td>Data String #13</td><td>Pin 31 - GPIO6</td></tr>
<tr><td>Data String #14</td><td>Pin 33 - GPIO13</td></tr>
<tr><td>Data String #15</td><td>Pin 37 - GPIO26</td></tr>
<tr><td>Data String #16</td><td>Pin 38 - GPIO20</td></tr>
<tr><td>Clock</td><td>Pin 13 - GPIO27</td></tr>
<tr><td>Ground</td><td>Pin 25 - GND</td></tr>
<tr><td>Pixel Power</td><td>Not Connected to Pi</td></tr>
</table>
</center>
</p>

<p><b>Generic UDP</b> — Sends each frame's channel data to an IP address and port as one UDP packet laid out by the <b>Data</b> tokens, separated by spaces: <code>{data}</code> is the channel data; <code>{S1}</code> the channel count as one byte; <code>{S2}</code> the channel count as two bytes, low byte first, and <code>{s2}</code> high byte first; <code>{P1}</code>, <code>{P2}</code> and <code>{p2}</code> the same for the pixel count (channels / 3); <code>0x41</code> or <code>#41</code> a byte given in hex.</p>

<p><b>GPIO</b> — The GPIO output can drive a single GPIO pin high or low based on a channel's value being zero (low) or non-zero (high). This may be used to drive output relays or trigger other attached devices.</p>
<p>
<center>
<b>GPIO Pins available on the Pi model B and B+</b><br>
<table border='1' cellpadding='4' cellspacing='1'>
<tr><th>Name</th><th>BCM Pin #</th><th>Model B</th><th>Model B+</th></tr>
<tr><td>GPIO0</td><td>17</td><td>P1 - Pin 11</td><td>J8 - Pin 11</td></tr>
<tr><td>GPIO1</td><td>18</td><td>P1 - Pin 12</td><td>J8 - Pin 12</td></tr>
<tr><td>GPIO2</td><td>27</td><td>P1 - Pin 13</td><td>J8 - Pin 13</td></tr>
<tr><td>GPIO3</td><td>22</td><td>P1 - Pin 15</td><td>J8 - Pin 15</td></tr>
<tr><td>GPIO4</td><td>23</td><td>P1 - Pin 16</td><td>J8 - Pin 16</td></tr>
<tr><td>GPIO5</td><td>24</td><td>P1 - Pin 18</td><td>J8 - Pin 18</td></tr>
<tr><td>GPIO6</td><td>25</td><td>P1 - Pin 22</td><td>J8 - Pin 22</td></tr>
<tr><td>GPIO7</td><td>4</td><td>P1 - Pin 7</td><td>J8 - Pin 7</td></tr>
<tr><td>GPIO8</td><td>28</td><td>P5 - Pin 3</td><td>N/A</td></tr>
<tr><td>GPIO9</td><td>29</td><td>P5 - Pin 4</td><td>N/A</td></tr>
<tr><td>GPIO10</td><td>30</td><td>P5 - Pin 5</td><td>N/A</td></tr>
<tr><td>GPIO11</td><td>31</td><td>P5 - Pin 6</td><td>N/A</td></tr>
<tr><td>GPIO21</td><td>5</td><td>N/A</td><td>J8 - Pin 29</td></tr>
<tr><td>GPIO22</td><td>6</td><td>N/A</td><td>J8 - Pin 31</td></tr>
<tr><td>GPIO23</td><td>13</td><td>N/A</td><td>J8 - Pin 33</td></tr>
<tr><td>GPIO24</td><td>19</td><td>N/A</td><td>J8 - Pin 35</td></tr>
<tr><td>GPIO25</td><td>26</td><td>N/A</td><td>J8 - Pin 37</td></tr>
<tr><td>GPIO26</td><td>12</td><td>N/A</td><td>J8 - Pin 32</td></tr>
<tr><td>GPIO27</td><td>16</td><td>N/A</td><td>J8 - Pin 36</td></tr>
<tr><td>GPIO28</td><td>20</td><td>N/A</td><td>J8 - Pin 38</td></tr>
<tr><td>GPIO29</td><td>21</td><td>N/A</td><td>J8 - Pin 40</td></tr>
</table>
<br>
<b>GPIO Outputs on the PiFace</b><br>
<table border='1' cellpadding='4' cellspacing='1'>
<tr><th>Name</th><th>Pin #</th></tr>
<tr><td>Output 1</td><td>200</td></tr>
<tr><td>Output 2</td><td>201</td></tr>
<tr><td>Output 3</td><td>202</td></tr>
<tr><td>Output 4</td><td>203</td></tr>
<tr><td>Output 5</td><td>204</td></tr>
<tr><td>Output 6</td><td>205</td></tr>
<tr><td>Output 7</td><td>206</td></tr>
<tr><td>Output 8</td><td>207</td></tr>
</table>
</center>
</p>

<p><b>GPIO-595</b> — The GPIO-595 output can drive up to 16 daisy-chained 74HC595 Shift Register IC's using a set of 3 GPIO Output pins. See the table below for connection information. Pick one set of outputs 'GPIO 17-18-27' or 'GPIO 22-23-24', do not connect the 74HC595 to both sets of GPIO Pins.</p>
<p>
<center>
<b>GPIO-595 Output Connections</b><br>
<table border='1' cellpadding='4' cellspacing='1'>
<tr><th rowspan='2'>Function</th><th rowspan='2'>74HC595<br>Pin #</th>
	<th colspan='2'>GPIO 17-18-27</th>
	<th colspan='2'>GPIO 22-23-24</th></tr>
<tr><th>BCM GPIO</th><th>Pin #</th><th>BCM GPIO</th><th>Pin #</th></tr>
<tr><td>Clock</td><td>11 - SRCLK</td><td>BCM 17</td><td>P1 - Pin 11</td><td>BCM 22</td><td>P1 - Pin 15</td></td></tr>
<tr><td>Data</td><td>14 - SER</td><td>BCM 18</td><td>P1 - Pin 12</td><td>BCM 23</td><td>P1 - Pin 16</td></tr>
<tr><td>Latch</td><td>12 - RCLK</td><td>BCM 27</td><td>P1 - Pin 13</td><td>BCM 24</td><td>P1 - Pin 18</td></tr>
</table>
</center>
</p>

<p><b>DPIPixels</b> — The DPIPixels Channel Output on the Raspberry Pi can drive up to 24 strings of LED pixels connected directly to the GPIO pins (a voltage shifter might also be needed since the GPIO pins are only 3.3V). The number of pixels is determined by the frame rate and protocol. For example, at 20 FPS over 1,600 WS281X pixels can be chained from each GPIO pin (each WS281X pixel takes 30 usec), allowing a Raspberry Pi to run close to 40K WS281x pixels at 20 FPS. <a id="more-dpi-info" href="#">Click here to show/hide more info</a>. <b>NOTE: The PiHat DPIPixels Channel Output is pin-compatible with the older RPIWS281X Channel Output but allows the onboard audio on the Pi to continue to function.</b></p>
<p class="more-dpi-info">DPI redirects video output from the GPU onto selected GPIO pins. The RPi GPU serves as a high-speed 24-bit parallel port dongle, repeatedly refreshing the LED pixels from a GPU framebuffer and off-loading time-critical I/O from the RPi general processor cores.</p>
<p class="more-dpi-info">GPIO pins that are used for DPI are not available for other functions such as SPI, PMW, UART serial output, or sensors, but each GPIO can be configured individually for DPI so conflicts can be avoided - the tradeoff is fewer DPI Channel Outputs available for LED pixels.</p>
<p class="more-dpi-info">
<center class="more-dpi-info" NOTE="table won't hide without this">
<b>DPI Output Connections</b><br>
<table border="1" cellpadding="4" cellspacing="1" style="margin: 0 40px;">
<tr><th>RPi Pins</th><th>Function</th><th>Notes</th></tr>
<tr><td>GPIO 0 - 3</td><td>Normal function</td><td>DPI uses these pins for video CLK, EN, HSYNC and VSYNC signals, which are not useful for Channel Outputs. These pins can be used for normal purposes.</td></tr>
<tr><td style="white-space: nowrap;">GPIO 4 - 27</td><td style="white-space: nowrap;">Channel Outputs</td><td>GPIO 4 - 27 can optionally be used for pixel data or control signals. Otherwise, these pins are available for normal purposes.</td></tr>
<tr><td>V+</td><td><em>Do not connect</em></td><td>The RPi power supply is not strong enough to run large numbers of LED pixels. A separate power supply must be used.</td></tr>
<tr><td>Ground</td><td>Common</td><td>RPi ground must be connected to LED pixel ground to establish a common reference voltage.</td></tr>
</table>
</center>
</p>
<p class="more-dpi-info">DPI Channel Output in FPP currently only supports WS281X, but additional protocols might be added in future. DPI could also be used for servo or DC dimmer control, but AC (phase angle) dimming is currently not possible directly from the GPIO pins because the RPi GPU is not synced to AC line voltage (an external controller with AC zero-cross detection would be needed).</p>

<h4>Tips for all outputs</h4>
<ul>
    <li>When using a cape or hat, let FPP auto-detect it — the <b>Channel Outputs</b> header shows which cape was found. Follow the cape vendor’s wiring for pixel ports; the tables above show the underlying SoC mapping when no cape overrides it.</li>
    <li>USB serial adapters are numbered in the order they are found, so with more than one plugged in, <code>ttyUSB0</code> can be a different adapter after a reboot. For a serial output on a USB adapter pick the port's <code>serial/by-id</code> name, which belongs to that adapter, or for an adapter with no serial number its <code>serial/by-path</code> name, which follows the USB socket it is plugged into. Each entry shows the <code>tty</code> it is now.</li>
    <li>Avoid channel overlaps unless you want two outputs to mirror each other. The Validation after Save warns about overlaps.</li>
    <li>For network outputs (E1.31, DDP, ArtNet), put FPP and the controllers on the same subnet and verify with <b>Network Settings</b> that the IP and netmask are correct. Test with <b>Display Testing</b> to confirm lights respond.</li>
    <li>Power injection is always separate from the Pi — never power large pixel strings from the Pi’s 5V pin.</li>
</ul>

<style>
.back2top {
        display: block;
        margin-left: auto;
        margin-right: 0;
        z-index: 99;
        background: red;
        color: #fff;
        border-radius: 30px;
        padding: 15px;
        font-weight: bold;
        line-height: normal;
        border: none;
        opacity: 0.5;
    }
.more-dpi-info {
        display: none;
    }
#helpText {
    position: relative;
}
</style>
<button type="button" class="back2top">Back to top</button>
<script type="application/javascript">
$(document).ready(function() {
  $(".back2top").click(() => $("#dialog-help").animate({scrollTop: 0}, "slow"));
  $("#more-dpi-info").click(() => $(".more-dpi-info").toggle({duration: 400}));
});
</script>
