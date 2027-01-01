<?
if (file_exists(__DIR__ . "/fppdefines.php")) {
	include_once __DIR__ . '/fppdefines.php';
} else {
	include_once __DIR__ . '/fppdefines_unknown.php';
}
?>
<script>
	$(document).ready(function () {
		$('.default-value').each(function () {
			var default_value = this.value;
			$(this).on("focus", function () {
				if (this.value == default_value) {
					this.value = '';
					$(this).css('color', '#333');
				}
			});
			$(this).on("blur", function () {
				if (this.value == '') {
					$(this).css('color', '#999');
					this.value = default_value;
				}
			});
		});

		$('#txtUniverseCount').on('focus', function () {
			$(this).select();
		});

		var sortableOptions = {
			start: function (event, ui) {
				start_pos = ui.item.index();
			},
			update: function (event, ui) {
				SetUniverseInputNames();
			},
			beforeStop: function (event, ui) {
				//undo the firefox fix.
				// Not sure what this is, but copied from playlists.php to here
				if (navigator.userAgent.toLowerCase().match(/firefox/) && ui.offset !== undefined) {
					$(window).off('scroll.sortableplaylist');
					ui.helper.css('margin-top', 0);
				}
			},
			helper: function (e, ui) {
				ui.children().each(function () {
					$(this).width($(this).width());
				});
				return ui;
			},
			scroll: true
		}
		if (hasTouch) {
			$.extend(sortableOptions, { handle: '.rowGrip' });
		}
		$('#tblUniversesBody').sortable(sortableOptions).disableSelection();


		$('#tblUniversesBody').on('mousedown', 'tr', function (event, ui) {
			$('#tblUniversesBody tr').removeClass('selectedEntry');
			$(this).addClass('selectedEntry');
			var items = $('#tblUniversesBody tr');
			UniverseSelected = items.index(this);
		});

		$('#frmUniverses').on("submit", function (event) {
			event.preventDefault();
			if (!UniverseSaveAllowed()) {
				return false;
			}
			var success = validateUniverseData(false);
			if (success == true) {
				postUniverseJSON(false);
				return false;
			}
			else {
				DialogError("Save E1.31 Universes", "Validation Failed");
			}
		});

		InitializeUniverses();
		getUniverses('TRUE', 0);
		// keep the pacing max-fps estimate live as rows are edited
		$('#tblUniverses').on('change', 'input, select', function () {
			CalculatePacingMaxFPS();
		});
	});

	<?
	function PopulateInterfaces()
	{
		global $settings;

		$interfaces = network_list_interfaces_array();
		$ifaceE131 = "";
		// legacy setting for the E131Interface
		if (isset($settings['E131interface'])) {
			$ifaceE131 = $settings['E131interface'];
		}
		$found = 0;
		if ($ifaceE131 == "") {
			// Nothing saved yet: select the interface fppd itself would use,
			// not a fixed "eth0" that a Mac or a Wi-Fi-only Pi doesn't have.
			$ifaceE131 = DefaultOutputInterface($interfaces, @net_get_interfaces() ?: array());
		}
		foreach ($interfaces as $iface) {
			$iface = preg_replace("/:$/", "", $iface);
			$ifaceChecked = "";
			if ($iface == $ifaceE131) {
				$ifaceChecked = " selected";
				$found = 1;
			}
			echo "<option value='" . $iface . "'" . $ifaceChecked . ">" . $iface . "</option>";
		}
		if (!$found && ($ifaceE131 != "")) {
			echo "<option value='" . $ifaceE131 . "' selected>" . $ifaceE131 . "</option>";
		}
	}
	?>

</script>

<div id='divE131'>


	<div id='divE131Data'>

		<div>



			<form id="frmUniverses">



				<div class="row tableTabPageHeader">
					<div class="col-md">
						<h2>E1.31 / ArtNet / DDP / KiNet</h2>
					</div>
					<div class="col-md-auto ms-lg-auto">
						<div class="form-actions">
							<input name="input" type="hidden" value="0">
							<input id="btnDeleteUniverses" class="buttons btn-outline-danger" type="button"
								value="Delete" onClick="DeleteUniverse(0);">
							<input id="btnCloneUniverses" class="buttons" type="button" value="Clone"
								onClick="CloneUniverse();">


							<input id="btnSaveUniverses" class="buttons btn-success ms-1" type="submit" value="Save" disabled>

						</div>
					</div>
				</div>
				<div id='outputOffWarning' style='display: none;' class='callout callout-warning'>
					<b>WARNING </b>universe outputs are active, but the primary channel output is disabled. No data
					will be sent. Check "Enable Output" below if if you wish to enable.
				</div>
				<div class="backdrop tableOptionsForm">
					<div class="row">
						<div class="col-md-auto">
							<div class="backdrop-dark form-inline enableCheckboxWrapper">

								<div><b>Enable Output:</b></div>
								<div> <input type="checkbox" id="E131Enabled"></div>

							</div>
						</div>
						<div class="col-md-auto form-inline" style='display: none;' id="sourceInterfaceDiv">
							<div><b>Source Interface:</b></div>
							<div><select class='form-select' id="selE131interfaces"
									title="The network port E1.31 multicast and sync, Art-Net broadcast, Art-Net sent from the ArtNet port (6454) and ArtSync go out of. Set it to the port your controllers are on: these packets are sent from its address, so on the wrong port they leave with an address the controllers can't answer, or not at all."><? PopulateInterfaces(); ?></select>
							</div>

						</div>
						<div class="col-md-auto form-inline<? if ($uiLevel < 1) { ?> d-none<? } ?>">
							<div><i class="fas fa-fw fa-graduation-cap ui-level-1"></i><b> Pacing:</b></div>
							<div>
								<select class='form-select' id="E131PacingRate" onchange="PacingRateChanged();"
									title="Maximum rate data is sent to each unicast controller. Pacing to what the controller's port can absorb prevents switch buffer overruns and silently dropped packets. Most pixel controllers have 100Mbps ports, so 90Mbps is recommended. Multicast/broadcast are not paced; Disabled sends at full line rate.">
									<option value="0">Disabled</option>
									<option value="30">30 Mbps</option>
									<option value="45">45 Mbps</option>
									<option value="90" selected>90 Mbps</option>
									<option value="200">200 Mbps</option>
									<option value="450">450 Mbps</option>
									<option value="900">900 Mbps</option>
								</select>
							</div>
						</div>
						<div class="col-md-auto form-inline<? if ($uiLevel < 1) { ?> d-none<? } ?>">
							<div><i class="fas fa-fw fa-graduation-cap ui-level-1"></i><b> Sending:</b></div>
							<div>
								<select class='form-select' id="E131ThreadedOutput">
									<option value="0">Single-Threaded Blocking</option>
									<option value="1" selected>Multi-Threaded Blocking</option>
									<option value="2">Single-Threaded Non-Blocking</option>
									<option value="3">Multi-Threaded Non-Blocking</option>
								</select>
							</div>
						</div>
						<div class="col-md-auto form-inline<? if ($uiLevel < 1) { ?> d-none<? } ?>">
							<div><i class="fas fa-fw fa-graduation-cap ui-level-1"></i><b> ArtSync:</b></div>
							<div><input type="checkbox" id="E131ArtNetSync" onchange="UpdateSourceInterfaceVisibility();"
									title="Broadcast an Art-Net ArtSync packet after each frame, so controllers that support it show every universe of the frame at the same moment. It goes to every node on the network, so leave it off when more than one player sends Art-Net there: a controller can latch a frame on another player's sync. Has no effect on E1.31 (sync is set per output with its Sync Universe) or DDP."></div>
						</div>
						<div class="col-md-auto form-inline">
							<div><b>Outputs Count: </b></div>
							<div><input id="txtUniverseCount" class="default-value" type="text"
									value="Enter Universe Count" size="3" maxlength="3"></div>
							<div><input id="btnUniverseCount" onclick="SetUniverseCount(0);" type="button"
									class="buttons" value="Set"></div>
							<div><small id="pacingMaxFPS" class="text-muted ms-2"></small></div>
						</div>
					</div>
				</div>



				<div class='fppTableWrapper'>
					<div class='fppTableContents universeTable fullWidth fppFThScrollContainer' role="region"
						aria-labelledby="tblUniverses" tabindex="0">
						<table id="tblUniverses" class="fppSelectableRowTable fppStickyTheadTable">
							<thead id='tblUniversesHead'>
								<tr>
									<th class="tblScheduleHeadGrip"></th>
									<th aria-label='Output Number'>Output</th>
									<th aria-label='Output Enabled/Disabled status'>Active</th>
									<th aria-label='User Description'>Description</th>
									<th aria-label='Output Type'>Output <br>Type</th>
									<th aria-label='Unicast IP Address'>Unicast <br>Address</th>

									<th aria-label='FPP Start Channel'>FPP Start <br>Channel</th>
									<th aria-label='FPP End Channel'>FPP End <br>Channel</th>
									<th aria-label='Universe Number'>Universe #</th>
									<th aria-label='Universe Count for this controller'>Universe <br>Count</th>
									<th aria-label='Universe size'>Universe <br>Size</th>
									<th aria-label='Universe Priority' <? if ($uiLevel < 1) { ?> style="display:none;"
										<? } ?>>Universe <br>Priority</th>
									<th aria-label='E1.31 Synchronization Universe' <? if ($uiLevel < 1) { ?>
											style="display:none;" <? } ?>>Sync <br>Universe <span data-bs-toggle='tooltip'
											data-bs-html='true' data-bs-placement='auto'
											data-bs-title='Optional E1.31 sync universe. When set, data packets reference this sync universe and a sync packet is sent on it at the end of each frame. Set to 0 to disable.'><i
												class="fas fa-clock"></i></span></th>
									<th aria-label='Per-controller pacing rate override' <? if ($uiLevel < 1) { ?>
											style="display:none;" <? } ?>>Pacing <span data-bs-toggle='tooltip'
											data-bs-html='true' data-bs-placement='auto'
											data-bs-title='Maximum rate data is sent to this unicast controller. Default uses the global Pacing setting above; override it for a mix of controllers (e.g. a slower ESP32 vs. a gigabit FPP instance). Only applies to unicast outputs on an interface with the fq qdisc.'><i
												class="fas fa-gauge-high"></i></span></th>
									<th aria-label='Monitor controller'>Monitor <span data-bs-toggle='tooltip'
											data-bs-html='true' data-bs-placement='auto'
											data-bs-title='Check this controller is reachable: FPP pings it every 15 seconds, and if it stops answering (and does not answer a web request either) FPP stops sending to it and shows a warning until it answers again. Turn this off for a controller that does not answer ping, so it is always sent data.'><i
												class="fas fa-eye"></i></span></th>
									<th aria-label='Suppress Duplicate network packets'>DeDup <span
											data-bs-toggle='tooltip' data-bs-html='true' data-bs-placement='auto'
											data-bs-title='De-Duplication: Suppress sending duplicate network packets when channel data has not changed. Reduces network traffic and controller processing load.'><i
												class="fas fa-filter"></i></span></th>
									<th aria-label='Test ping controller or open its web page'>Ping / Open <span data-bs-toggle='tooltip'
											data-bs-html='true' data-bs-placement='auto'
											data-bs-title='Ping tests network connectivity to the controller. Open opens the controller&apos;s web page in a new tab, through this FPP&apos;s proxy if the controller is on the proxy list.'><i
												class="fas fa-network-wired"></i></span></th>
								</tr>
							</thead>
							<tbody id='tblUniversesBody'>
							</tbody>
						</table>
					</div>
				</div>
				<small class="text-muted">(Drag entry to reposition) </small>
			</form>
		</div>
	</div>

</div>