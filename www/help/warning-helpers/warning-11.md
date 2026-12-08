# Received bridging data while a sequence is running (ignored)

This is unexpected, and likely the sign of a configuration problem. 

Something is sending E1.31, DDP or Artnet data to FPP right now, or data is arriving on a DMX input, whilst FPP is running a sequence.  It could be xLights test mode, xLights output to lights, another FPP or perhaps other software you are using.  The warning names the protocol and the IP address of the first sender; "and others" means more than one is sending.  If the address is this FPP's own, check its own Channel Outputs.

The data is **ignored** and the sequence plays as normal: that is what **Bridge Data Priority** (Settings → Output) does when set to **Warn If Sequence Running**, the default.  **Prioritize Bridge** lets live data override the sequence; **Prioritize Sequence** ignores it without the warning.

Check that you do not have this controller configured as a UDP output on any other FPP devices.  If you do, xLights may have configured that for you.  If this FPP is a remote, double check that this controller is set to 'xLights Only' in Xlights and not 'Active'.  If you change this, you will have to manually remove the offending entries, because xLights/FPP Connect only adds them and never removes them.

Note: on a device that has a cape or hat installed, the network/UDP outputs are hidden while **User Interface Level** is set to **Basic**.  Set it to **Advanced** on that device's System settings page to see and edit the UDP outputs.
