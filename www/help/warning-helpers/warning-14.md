# Network Output Has No Usable Address
FPP could not work out where to send a network output, so that output has been disabled. Its host name could not be resolved by DNS, or its IP address is blank or not a valid one (`192.168.1.256`, say).

1. Open [Channel Outputs](../../channeloutputs.php) and check the address of each network output (E1.31, DDP, ArtNet, KiNet, Twinkly, and Generic UDP on the Other tab). For an output with no address, enter one, or untick **Active** if it isn't in use.
2. Prefer a numeric IP address, or make sure the host name resolves on your network.
3. The output stays disabled until you correct the address and the outputs reload — save the [Channel Outputs](../../channeloutputs.php) page (which re-initializes the outputs) or restart FPP. FPP only resolves the name when the output starts, so it will not recover on its own.

Note: on a device that has a cape or hat installed, the network/UDP outputs are hidden while **User Interface Level** is set to **Basic**. Set it to **Advanced** on the [System](../../settings.php#settings-system) settings page to see and edit them.
