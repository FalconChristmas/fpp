<?

/**
 * Proxy a backups API request to a remote FPP instance.
 *
 * The backup page lets the user list/copy backups to and from other FPP systems.
 * Rather than have the browser make cross-origin requests to every remote (which
 * required adding every remote IP to the Apache Content-Security-Policy header --
 * see the now-removed CSP_AllowRemoteSystems()), the browser calls the local
 * endpoint with ?ip=<address> and the local instance makes the call server-side.
 * This matches how the MultiSync page reaches remotes (see channel.php's ?ip=
 * handling and remoteAction()).
 *
 * @param string $remotePath Path after "/api/backups/" on the remote (already URL-safe).
 * @param string $method     'GET' or 'POST'.
 * @return mixed json() response: the remote's decoded body, or an error object.
 */
function ProxyBackupToRemote($remotePath, $method = 'GET')
{
	$ip = $_GET['ip'];

	// Accept IPv4 and IPv6 (the latter is common on residential networks where
	// remotes have globally-routable addresses).
	if (!filter_var($ip, FILTER_VALIDATE_IP)) {
		http_response_code(400);
		return json(array('Status' => 'Error', 'Message' => 'Invalid IP address'));
	}

	// IPv6 literals must be bracketed in a URL.
	$url = 'http://' . fppUrlHostPort($ip) . '/api/backups/' . $remotePath;

	$curl = curl_init($url);
	curl_setopt($curl, CURLOPT_FOLLOWLOCATION, true);
	curl_setopt($curl, CURLOPT_RETURNTRANSFER, true);
	curl_setopt($curl, CURLOPT_CONNECTTIMEOUT_MS, 2000);
	curl_setopt($curl, CURLOPT_TIMEOUT_MS, 15000);
	if ($method === 'POST') {
		curl_setopt($curl, CURLOPT_POST, true);
		curl_setopt($curl, CURLOPT_POSTFIELDS, '');
	}
	$body = curl_exec($curl);
	$responseCode = curl_getinfo($curl, CURLINFO_RESPONSE_CODE);
	curl_close($curl);

	if ($body === false || $responseCode != 200) {
		http_response_code(502);
		return json(array('Status' => 'Error', 'Message' => 'Could not reach remote system ' . $ip));
	}

	$data = json_decode($body, true);
	if ($data === null) {
		http_response_code(502);
		return json(array('Status' => 'Error', 'Message' => 'Invalid response from remote system ' . $ip));
	}

	return json($data);
}

/**
 * Get available backups from subdir
 *
 * Returns a list of full system backup directories within the given path,
 * skipping entries that are FPP media subdirectories rather than backup folders
 * (i.e. when the scanned path is itself the root of a media tree).
 *
 * @param string $backupDir Absolute path to the directory to scan.
 * @return array List of relative directory paths found under $backupDir.
 */
function GetAvailableBackupsFromDir($backupDir)
{
	$dirs = array();

	// The exclude list is a FIXED set of known media subdirectory names, NOT a
	// scandir() of the live media directory. It used to be the latter, which meant
	// any stray folder in media/ silently hid the identically named backup folder
	// on the drive -- and restoring a backup with path '/' copies the drive's whole
	// root into media/, creating exactly those strays. That made a single restore
	// permanently hide every backup on the drive. See issue #2856.
	$excludeList = GetFPPMediaDirNames();

	array_push($dirs, '/');

	foreach (scandir($backupDir) as $fileName) {
		if (($fileName != '.') &&
			($fileName != '..') &&
			(!in_array($fileName, $excludeList)) &&
			(is_dir($backupDir . '/' . $fileName))) {
			array_push($dirs, $fileName);

			foreach (scandir($backupDir . '/' . $fileName) as $subfileName) {
				if (($subfileName != '.') &&
					($subfileName != '..') &&
					(!in_array($subfileName, $excludeList)) &&
					(is_dir($backupDir . '/' . $fileName . '/' . $subfileName))) {
					array_push($dirs, $fileName . '/' . $subfileName);
				}
			}
		}
	}

	return $dirs;
}

/**
 * Get available backups
 *
 * Returns a list of full system backup files stored in the local `backups/` directory.
 *
 * @route GET /api/backups/list
 * @response 200 List of backup directory names
 * ```json
 * ["/", "FPPDevP4", "FPPDevP4_2026_05_02"]
 * ```
 */
function GetAvailableBackups()
{
	global $settings;
	if (isset($_GET['ip'])) {
		return ProxyBackupToRemote('list');
	}
	return json(GetAvailableBackupsFromDir($settings['mediaDirectory'] . '/backups/'));
}

/**
 * Get devices available for backups
 *
 * Returns a list of devices (e.g. USB drives, SSDs) attached to the system that can be used for backups.
 *
 * @route GET /api/backups/devices
 * @response 200 List of available backup devices
 * ```json
 * [
 *   {
 *     "name": "sda1",
 *     "size": 7.5,
 *     "model": "Cruzer Blade",
 *     "vendor": "SanDisk"
 *   }
 * ]
 * ```
 */
function RetrieveAvailableBackupsDevices()
{
	if (isset($_GET['ip'])) {
		return ProxyBackupToRemote('devices');
	}
	$devices = GetAvailableBackupsDevices();

	return json($devices);
}

/**
 * Get list of backups on device
 *
 * Returns a list of full system backup files stored on the specified device (e.g. a USB drive).
 *
 * @route GET /api/backups/list/{DeviceName}
 * @response 200 List of backup directory names on the device
 * ```json
 * ["/", "FPPDevP4", "FPPDevP4_2026_05_02"]
 * ```
 */
function GetAvailableBackupsOnDevice()
{
	global $SUDO;
	$deviceName = params('DeviceName');
	if (isset($_GET['ip'])) {
		return ProxyBackupToRemote('list/' . rawurlencode($deviceName));
	}
	$dirs = array();

	// Use a per-device mountpoint so concurrent requests for sda1 and sdb1
	// do not race on the shared /mnt/tmp (see DriveMountHelper locking).
	// Validation in DriveMountHelper allows /mnt/tmp_<dev>.
	$mountPath = '/mnt/tmp_' . $deviceName;
	// With result codes a refusal comes back as array('error' => ...), not as
	// already-encoded JSON, which json() here would encode a second time and
	// the dialog would list one character per row.
	$result = DriveMountHelper($deviceName, 'GetAvailableBackupsFromDir', array($mountPath . '/'), $mountPath, true, false, true);
	if (isset($result['error'])) {
		return json(array($result['error']));
	}

	return json($result['dirs']);
}

/**
 * Mount device (with callback)
 *
 * Mounts the specified device and performs a task via the callback function (if specified).
 *
 * @param string $deviceName              The device to be mounted.
 * @param string $usercallback_function   The function to call once mounting is completed.
 * @param array  $functionArgs            Arguments passed to the callback; order and count MUST match the callback signature.
 * @param string $mountPath               Path where the device will be mounted. Default: /mnt/tmp.
 * @param bool   $unmountWhenDone         Whether to automatically unmount the device when done.
 * @param bool   $globalNameSpace         Whether to use nsenter to mount under the root mount namespace.
 * @param bool   $returnResultCodes       Whether to return output and result codes of the commands that were run.
 * @return mixed Callback return value, or an array with detailed command results when $returnResultCodes is true
 *               (just array('error' => <reason>) if it refused to mount).
 */
function DriveMountHelper($deviceName, $usercallback_function, $functionArgs = array(), $mountPath = '/mnt/tmp', $unmountWhenDone = true, $globalNameSpace = false, $returnResultCodes = false)
{
	global $SUDO;
	$dirs = array();
	$nsEnter = '';
	$fsTypeOutput = $mountCmdOutput = $unmountCmdOutput = array();
	$unmountCmdResultCode = null;

	// Validate deviceName strictly — only real block devices. Prevents injection like "sda1; rm -rf /".
	if (!preg_match('/^(sd[a-z][0-9]*|mmcblk[0-9]+p[0-9]+|nvme[0-9]+n[0-9]+p[0-9]+)$/', $deviceName)) {
		array_push($dirs, "ERROR: Invalid device name");
		return $returnResultCodes ? array('error' => end($dirs)) : json($dirs);
	}
	// Validate mountPath stays under /mnt — prevents traversal like "/mnt/tmp; rm -rf /".
	if (!preg_match('#^/mnt(/[A-Za-z0-9._-]+)?$#', $mountPath)) {
		array_push($dirs, "ERROR: Invalid mount path");
		return $returnResultCodes ? array('error' => end($dirs)) : json($dirs);
	}

	// Prevent concurrent mounts to the same mountpoint from racing.
	// When multiple USB drives are present the UI fires api/backups/list/sda1
	// and api/backups/list/sdb1 concurrently; without serialization the second
	// umount would pull the first mount out from under its scandir, making it
	// appear as "/" only. A file lock serializes the mount/scan/umount.
	// Use a per-mountpoint lock so sda1 and sdb1 (now on /mnt/tmp_sda1 etc.)
	// can run concurrently; requests for the same device remain serialized.
	// The device is locked too, and first: a remote's mount of sda1 on
	// /mnt/remote_filecopy otherwise lands while a listing still has it on
	// /mnt/tmp_sda1, and is refused as "Partition is mounted on" (issue #3107).
	// The wait is limited to 30 s, inside copy_settings_to_storage.sh's 60 s
	// curl limit: a mount that got the lock after the remote had given up and
	// sent its unmount would stay mounted for good.
	// Never call DriveMountHelper from a callback: the inner call would wait on
	// the outer call's lock.
	$lockFps = array();
	foreach (array('dev_' . $deviceName, preg_replace('/[^A-Za-z0-9]/', '_', $mountPath)) as $lockKey) {
		$lockFile = '/tmp/fpp_backup_mount_' . $lockKey . '.lock';
		$lockFp = @fopen($lockFile, 'c');
		if (!$lockFp) {
			// Made by another user (root): flock only needs it open.
			$lockFp = @fopen($lockFile, 'r');
		}
		if (!$lockFp) {
			error_log("DriveMountHelper: can't open $lockFile, so $deviceName is not locked");
			continue;
		}
		$deadline = time() + 30;
		while (!flock($lockFp, LOCK_EX | LOCK_NB)) {
			if (time() >= $deadline) {
				fclose($lockFp);
				foreach (array_reverse($lockFps) as $heldFp) {
					flock($heldFp, LOCK_UN);
					fclose($heldFp);
				}
				array_push($dirs, "ERROR: $deviceName is busy with another request, try again shortly");
				return $returnResultCodes ? array('error' => end($dirs)) : json($dirs);
			}
			usleep(200000);
		}
		$lockFps[] = $lockFp;
	}
	$releaseLocks = function () use ($lockFps) {
		foreach (array_reverse($lockFps) as $lockFp) {
			flock($lockFp, LOCK_UN);
			fclose($lockFp);
		}
	};

	//Run commands so mount is available to entire system
	if ($globalNameSpace === true) {
		//Since Apache sandboxes all mount interactions and makes them private to the apache process(s)
		//https://manpages.ubuntu.com/manpages/bionic/man1/nsenter.1.html
		//Run commands under the root (process 1) mount namespace so the mounted device is available to the entire system
		$nsEnter = ' nsenter -m -t 1 ';
	}

	// unmount just in case — quote mountPath so it cannot be split on space/;.
	exec($SUDO . $nsEnter . ' umount -- ' . escapeshellarg($mountPath));

	$unusable = CheckIfDeviceIsUsable($deviceName);
	if ($unusable != '') {
		array_push($dirs, $unusable);
		$releaseLocks();
		return $returnResultCodes ? array('error' => $unusable) : json($dirs);
	}

	exec($SUDO . $nsEnter . ' mkdir -p -- ' . escapeshellarg($mountPath));

	$devPath = "/dev/" . $deviceName;
	$fsType = exec($SUDO . $nsEnter . ' file -sL -- ' . escapeshellarg($devPath), $fsTypeOutput, $fsTypeResultCode);

	$mountCmd = '';
	$isFatMount = false;
	// Same mount options used in scripts/copy_settings_to_storage.sh
	$devArg = escapeshellarg($devPath);
	$mntArg = escapeshellarg($mountPath);
	if (preg_match('/BTRFS/', $fsType)) {
		$mountCmd = "mount -t btrfs -o noatime,nodiratime,compress=zstd,nofail -- $devArg $mntArg";
	} else if ((preg_match('/FAT/', $fsType)) ||
		(preg_match('/DOS/', $fsType))) {
		// FAT/exFAT have no on-disk ownership, so it must be set at mount time to
		// match the *actual* fpp uid/gid (not hardcoded) -- otherwise the rsyncd
		// [remote_filecopy] module (which drops privileges to the real fpp uid)
		// can't write into the mount. See issue #2782.
		$isFatMount = true;
		$fppIds = GetFPPUserIds();
		$mountCmd = "mount -t auto -o noatime,nodiratime,exec,nofail,uid=" . (int)$fppIds['uid'] . ",gid=" . (int)$fppIds['gid'] . " -- $devArg $mntArg";
	} else {
		// Default to ext4
		$mountCmd = "mount -t ext4 -o noatime,nodiratime,nofail -- $devArg $mntArg";
	}

	exec($SUDO . $nsEnter . ' ' . $mountCmd, $mountCmdOutput, $mountCmdResultCode);

	// Unlike FAT/exFAT, ext4/btrfs persist real on-disk ownership, so a drive
	// previously written to by an FPP box with a different fpp uid (500 vs 1000
	// -- see issue #2782) can leave fpp unable to write into it here (e.g. the
	// initial mkdir of a TOREMOTE backup folder). Reconcile the mount root's
	// ownership so that at least fails; a full recursive chown is deliberately
	// NOT done here since this helper mounts on every backup listing/read, not
	// just writes, and a large drive's existing content would make that slow.
	if (!$isFatMount && $mountCmdResultCode == 0) {
		$fppIds = GetFPPUserIds();
		exec($SUDO . $nsEnter . ' chown ' . (int)$fppIds['uid'] . ':' . (int)$fppIds['gid'] . ' -- ' . escapeshellarg($mountPath));
	}

	if (isset($usercallback_function) && !empty($functionArgs)) {
		//Call the function that will do some work in the mounted directory
		$dirs = call_user_func_array($usercallback_function, $functionArgs);
	}

	//Unmount by default before we finish
	if ($unmountWhenDone === true) {
		$umountCmd = exec($SUDO . $nsEnter . ' umount -l -- ' . escapeshellarg($mountPath), $unmountCmdOutput, $unmountCmdResultCode);
	}

	//Return more detail about the what has happened with each command
	if ($returnResultCodes === true) {
		$releaseLocks();
		return (array('dirs' => $dirs,
			'fsType' => array('fsTypeOutput' => $fsTypeOutput, 'fsTypeResultCode' => $fsTypeResultCode),
			'mountCmd' => array('mountCmdOutput' => $mountCmdOutput, 'mountCmdResultCode' => $mountCmdResultCode, 'mountCmdResultCodeText' => MountReturnCodeMap($mountCmdResultCode), 'actualMountCmd' => $mountCmd),
			'unmountCmd' => array('unmountCmdOutput' => $unmountCmdOutput, 'unmountCmdResultCode' => $unmountCmdResultCode),
			'args' => array('mountPath' => $mountPath, 'unmountWhenDone' => $unmountWhenDone, 'globalNameSpace' => $globalNameSpace)
		)
		);
	}

	$releaseLocks();
	return ($dirs);
}

/**
 * Mount device
 *
 * Mounts the specified device to `/mnt/{MountLocation}` (defaults to `/mnt/api_mount`).
 *
 * @route POST /api/backups/devices/mount/{DeviceName}/{MountLocation}
 * @response 200 Device mounted successfully
 * ```json
 * {
 *   "Status": "OK",
 *   "Message": "Device (sda1) mounted at (/mnt/api_mount)",
 *   "MountLocation": "/mnt/api_mount"
 * }
 * ```
 */
function MountDevice()
{
	$drive_mount_location = "/mnt/api_mount";
	//get the device name
	$deviceName = params('DeviceName');
	$mountLocation = params('MountLocation');
	//If a mount location was supplied, adjust the drive mount location to latch it
	if (isset($mountLocation) && !empty($mountLocation)) {
		if (!preg_match('/^[A-Za-z0-9._-]+$/', $mountLocation)) {
			return json(array('Status' => 'Error', 'Message' => 'Invalid mount location'));
		}
		$drive_mount_location = "/mnt/" . $mountLocation;
	}

	$mountResultCode = $mountResultCodeText = null;
	$result = array();

	//Make sure we have a valid device name supplied
	if (isset($deviceName) && ($deviceName !== "no" || $deviceName !== "")) {
		if (!preg_match('/^(sd[a-z][0-9]*|mmcblk[0-9]+p[0-9]+|nvme[0-9]+n[0-9]+p[0-9]+)$/', $deviceName)) {
			return json(array('Status' => 'Error', 'Message' => 'Invalid device name'));
		}
		//Mount the device at the specified location
		$mountResult = DriveMountHelper($deviceName, '', array(), $drive_mount_location, false, true, true);

		// Refused before mounting, e.g. already mounted elsewhere. The reason goes
		// in Message, which is what a remote's backup output shows.
		if (isset($mountResult['error'])) {
			$reason = preg_replace('/^ERROR: /', '', $mountResult['error']);
			$result = array('Status' => 'Error', 'Message' => 'Unable to mount device (' . $deviceName . ') under (' . $drive_mount_location . '): ' . $reason, 'MountLocation' => $drive_mount_location, 'Error' => $reason);
			error_log('MountDevice: ( ' . json($result) . ' )');
			return json($result);
		}

		//Check the relevant result code keys exist in the returned data
		if (array_key_exists('mountCmd', $mountResult) && array_key_exists('mountCmdResultCode', $mountResult['mountCmd'])) {
			$mountResultCode = $mountResult['mountCmd']['mountCmdResultCode'];
			$mountResultCodeText = $mountResult['mountCmd']['mountCmdResultCodeText'];
		}

		//Success
		if ($mountResultCode == 0) {
			$result = array('Status' => 'OK', 'Message' => 'Device (' . $deviceName . ') mounted at (' . $drive_mount_location . ')', 'MountLocation' => $drive_mount_location);
			//TODO REMOVE

			error_log('MountDevice: ( ' . json($result) . ' )');
		} else {
			//Some kind of failure
			$result = array('Status' => 'Error', 'Message' => 'Unable to mount device (' . $deviceName . ') under (' . $drive_mount_location . ')', 'MountLocation' => $drive_mount_location, 'Error' => $mountResultCodeText);
			error_log('MountDevice: ( ' . json($result) . ' )');
		}
	} else {
		$result = array('Status' => 'Error', 'Message' => 'Invalid Device Name Supplied');
		error_log('MountDevice: ( ' . json($result) . ' )');
	}

	return json($result);
}

/**
 * Unmount device
 *
 * Unmounts the drive at `/mnt/{MountLocation}` (defaults to `/mnt/api_mount`).
 * The mount location `filecopy:usb` is the drive that a USB File Copy left mounted
 * when it was killed; that is refused while a File Copy is using it.
 *
 * @route POST /api/backups/devices/unmount/{DeviceName}/{MountLocation}
 * @response 200 Device unmounted successfully
 * ```json
 * {
 *   "Status": "OK",
 *   "Message": "Device (sda1) unmounted from (/mnt/api_mount)",
 *   "MountLocation": "/mnt/api_mount"
 * }
 * ```
 */
function UnmountDevice()
{
	global $SUDO;
	$drive_mount_location = "/mnt/api_mount";
	$nsEnter = ' nsenter -m -t 1 ';

	//get the device name
	$deviceName = params('DeviceName');
	$mountLocation = params('MountLocation');
	if (isset($_GET['ip'])) {
		return ProxyBackupToRemote('devices/unmount/' . rawurlencode($deviceName) . '/' . rawurlencode($mountLocation), 'POST');
	}
	//If a mount location was supplied, adjust the drive mount location to latch it
	$fileCopyLock = '';
	if ($mountLocation === 'filecopy:usb') {
		// The lock copy_settings_to_storage.sh holds while it has a drive there
		$drive_mount_location = '/tmp/smnt';
		$fileCopyLock = ' flock -n -E 75 /run/fpp-filecopy-usb.lock ';
	} else if (isset($mountLocation) && !empty($mountLocation)) {
		if (!preg_match('/^[A-Za-z0-9._-]+$/', $mountLocation)) {
			return json(array('Status' => 'Error', 'Message' => 'Invalid mount location'));
		}
		$drive_mount_location = "/mnt/" . $mountLocation;
	}
	// Validate deviceName even for unmount — prevents injection via rmdir path confusion
	if (!preg_match('/^(sd[a-z][0-9]*|mmcblk[0-9]+p[0-9]+|nvme[0-9]+n[0-9]+p[0-9]+)$/', $deviceName)) {
		return json(array('Status' => 'Error', 'Message' => 'Invalid device name'));
	}

	$unmountCmdOutput = array();
	$unmountCmdResultCode = null;

	//Make sure we have a valid device name supplied
	if (isset($deviceName) && ($deviceName !== "no" || $deviceName !== "")) {
		// Nothing mounted there is not a failure (the copy dialog may unmount
		// after the backup script already has), and a different device mounted
		// there belongs to someone else, so leave it alone.
		$mountedSource = trim(shell_exec($SUDO . $nsEnter . ' findmnt -n --nofsroot -o SOURCE --mountpoint ' . escapeshellarg($drive_mount_location) . ' 2>/dev/null'));
		if ($mountedSource === '') {
			if ($fileCopyLock === '') {
				exec($SUDO . ' rmdir -- ' . escapeshellarg($drive_mount_location) . ' 2>/dev/null');
			}
			return json(array('Status' => 'OK', 'Message' => 'Nothing mounted at (' . $drive_mount_location . ')', 'MountLocation' => $drive_mount_location));
		}
		if ($mountedSource !== '/dev/' . $deviceName) {
			$result = array('Status' => 'Error', 'Message' => 'Not unmounting (' . $drive_mount_location . '): it holds ' . $mountedSource . ', not ' . $deviceName, 'MountLocation' => $drive_mount_location);
			error_log('UnmountDevice: ( ' . json($result) . ' )');
			return json($result);
		}

		//Unmount device from the root namespace (it will be mounted there)
		$umountCmd = exec($SUDO . $nsEnter . $fileCopyLock . ' umount -l -- ' . escapeshellarg($drive_mount_location), $unmountCmdOutput, $unmountCmdResultCode);
		if ($fileCopyLock !== '' && $unmountCmdResultCode == 75) {
			return json(array('Status' => 'Error', 'Message' => 'A File Copy is using this drive. Try again when it has finished.', 'MountLocation' => $drive_mount_location));
		}
		//This could be incorrect as this result codes are for the mount command, but will give us an idea
		$unmountCmdOutputText = MountReturnCodeMap($unmountCmdResultCode);

		//Remove the folder that is created for the device to be mounted under
		//(a File Copy keeps its own: one that just started may be about to use it)
		if ($fileCopyLock === '') {
			exec($SUDO . ' rmdir -- ' . escapeshellarg($drive_mount_location));
		}

		//Success
		if ($unmountCmdResultCode == 0) {
			$result = array('Status' => 'OK', 'Message' => 'Device (' . $deviceName . ') unmounted from (' . $drive_mount_location . ')', 'MountLocation' => $drive_mount_location);
			//TODO REMOVE
			error_log('UnmountDevice: ( ' . json($result) . ' )');
		} else {
			//Some kind of failure
			$result = array('Status' => 'Error', 'Message' => 'Unable to unmount device (' . $deviceName . ') from under (' . $drive_mount_location . ')', 'MountLocation' => $drive_mount_location, 'Error' => $unmountCmdOutputText);
			error_log('UnmountDevice: ( ' . json($result) . ' )');
		}
	} else {
		$result = array('Status' => 'Error', 'Message' => 'Invalid Device Name Supplied');
		error_log('UnmountDevice: ( ' . json($result) . ' )');
	}

	return json($result);
}

////
//Functions for JSON Configuration Backup API
/**
 * Get available JSON backups
 *
 * Returns a list of JSON configuration backups stored locally, or — if `jsonConfigBackupUSBLocation`
 * is set — a combined list from local storage and the configured USB device.
 *
 * @route GET /api/backups/configuration/list
 * @response 200 List of available JSON configuration backups
 * ```json
 * [
 *   {
 *     "backup_alternative_location": false,
 *     "backup_filedirectory": "/home/fpp/media/config/backups",
 *     "backup_filename": "FPP_all-backup_v6_20230124212305.json",
 *     "backup_comment": "FPP Settings - Disable Scheduler setting was set to ( 0 ).",
 *     "backup_time": "Tue Jan 24 21:23:05 2023",
 *     "backup_time_unix": "1674559385"
 *   },
 *   {
 *     "backup_alternative_location": true,
 *     "backup_filedirectory": "/mnt/tmp/Automatic_Backups/config/backups",
 *     "backup_filename": "FPP_all-backup_v6_20230124210519.json",
 *     "backup_comment": "Schedule was modified.",
 *     "backup_time": "Tue Jan 24 21:05:19 2023",
 *     "backup_time_unix": "1674558319"
 *   }
 * ]
 * ```
 */
function GetAvailableJSONBackups(){
	global $settings;

	$json_config_backup_filenames_on_alternative = array();
	$json_config_backup_filenames_clean = array();

	//Get the full directory path for the type of directory type we're processing
	$dir_jsonbackups = GetDirSetting('JsonBackups');

	//Grabs only the array keys which contain the JSON filenames
	$json_config_backup_filenames = (read_directory_files($dir_jsonbackups, false, true, 'asc'));
	//Process the backup files to extra some info about them
	$json_config_backup_filenames = process_jsonbackup_file_data_helper($json_config_backup_filenames, $dir_jsonbackups);

	//See what backups are stored on the selected storage device if it's value is set
	if (isset($settings['jsonConfigBackupUSBLocation']) && !empty($settings['jsonConfigBackupUSBLocation']) && strtolower($settings['jsonConfigBackupUSBLocation']) !== 'none') {
		$dir_jsonbackupsalternate = GetDirSetting('JsonBackupsAlternate');

		//$settings['jsonConfigBackupUSBLocation'] is the selected alternative drive to stop backups to
		$alternative_result = DriveMountHelper($settings['jsonConfigBackupUSBLocation'], 'read_directory_files', array($dir_jsonbackupsalternate, false, true, 'asc'), '/mnt/tmp', true, false, true);
		if (!isset($alternative_result['error'])) {
			//Process the backup files to extra some info about them
			$alternative_result = DriveMountHelper($settings['jsonConfigBackupUSBLocation'], 'process_jsonbackup_file_data_helper', array($alternative_result['dirs'], $dir_jsonbackupsalternate), '/mnt/tmp', true, false, true);
		}
		if (isset($alternative_result['error'])) {
			//The drive can't be used right now (mounted elsewhere, busy): still list the backups on this player
			error_log('GetAvailableJSONBackups: backups on ' . $settings['jsonConfigBackupUSBLocation'] . ' not listed - ' . $alternative_result['error']);
		} else {
			$json_config_backup_filenames_on_alternative = $alternative_result['dirs'];
		}
	}
	//Merge the results together, if the same backup name exists in the alternative backup location it will overwrite the record from the local cnfig directory
	$json_config_backup_filenames_clean = array_merge($json_config_backup_filenames, $json_config_backup_filenames_on_alternative);

	//Once merged - do another sort on the entries but sort on the backup_time_unix value
	usort($json_config_backup_filenames_clean, "sort_backup_time_asc");

	return json($json_config_backup_filenames_clean);
}

/**
 * Extracts metadata (comment, trigger source, timestamp) from a list of backup filenames.
 *
 * @param array  $json_config_backup_Data Associative array of backup filenames to raw file data.
 * @param string $source_directory        Absolute path to the directory containing the backup files.
 * @return array Processed array keyed by clean backup name with metadata fields.
 */
function process_jsonbackup_file_data_helper($json_config_backup_Data, $source_directory)
{
	global $settings;

	$json_config_backup_filenames_clean = array();

	//The comment and the trigger source are the only fields that live inside the
	//backup file itself, and a backup can be tens of megabytes.  Read them from
	//the metadata cache where we can - see GetBackupMetadataCachePath() - and only
	//open a backup whose size or mtime says the cached entry no longer describes it.
	$metadata_cache = LoadBackupMetadataCache();
	$metadata_cache_dirty = false;

	//process each of the backups and read out the backup comment, and work out the date it was created
	foreach ($json_config_backup_Data as $backup_filename => $backup_data) {
		//Only actual backup files.  The directory listing also returns anything
		//else that happens to be in there - a subdirectory (the blob store), a
		//README somebody dropped in - and the date parsing below cannot survive a
		//name it does not recognise: createFromFormat() returns false and calling
		//->format() on it is a fatal that takes out the whole listing, the Backups
		//page with it, and every settings-change backup (they prune through here).
		if (!str_ends_with(strtolower($backup_filename), '.json')) {
			continue;
		}

		$backup_data_comment = '';
		$backup_data_trigger_source = null;
		$backup_blob_refs = array();
		$backup_taken = null;
		$backup_alternative = false;
		$backup_filepath = $source_directory;
		//Check to see if the source direct is the same as the default or not, if it is't then the the directory is the alternative backup directory (USB or something)
		if ($source_directory !== GetDirSetting('JsonBackups')) {
			$backup_alternative = true;
		}

		//cleanup the filename so it can be used as as a ID
		$backup_filename_clean = trim(str_replace('.json', '', $backup_filename));

		$backup_fullpath = $backup_filepath . '/' . $backup_filename;
		clearstatcache(true, $backup_fullpath);
		$backup_file_size = @filesize($backup_fullpath);
		$backup_file_mtime = @filemtime($backup_fullpath);

		if (isset($metadata_cache[$backup_fullpath]) &&
			$metadata_cache[$backup_fullpath]['size'] === $backup_file_size &&
			$metadata_cache[$backup_fullpath]['mtime'] === $backup_file_mtime &&
			isset($metadata_cache[$backup_fullpath]['blob_refs']) &&
			array_key_exists('backup_taken', $metadata_cache[$backup_fullpath])) {
			//Cached: the file has not changed since we last read it
			$backup_data_comment = $metadata_cache[$backup_fullpath]['backup_comment'];
			$backup_data_trigger_source = $metadata_cache[$backup_fullpath]['backup_trigger_source'];
			$backup_blob_refs = $metadata_cache[$backup_fullpath]['blob_refs'];
			$backup_taken = $metadata_cache[$backup_fullpath]['backup_taken'];
		} else {
			//Read the backup file so we can extract some metadata
			$raw_backup_data = file_get_contents($backup_fullpath);
			//Which blobs this backup holds on to, so that pruning can tell which
			//blobs are still needed without decoding anything.  Read off the
			//encoded text - see BackupBlobRefsInJson().
			$backup_blob_refs = array_values(BackupBlobRefsInJson($raw_backup_data));

			$decoded_backup_data = json_decode($raw_backup_data, true);
			if (is_null($decoded_backup_data)) {
				$decode_error_result = array('Status' => 'Error', 'Message' => 'Unable to decode JSON backup file (' . $backup_fullpath, 'IsReadable' => is_readable($backup_fullpath), 'FileContent' => $raw_backup_data);
				error_log('process_jsonbackup_file_data_helper: ( ' . json_encode($decode_error_result) . ' )');
			}
			unset($raw_backup_data);

			if (is_array($decoded_backup_data) && array_key_exists('backup_comment', $decoded_backup_data)) {
				$backup_data_comment = $decoded_backup_data['backup_comment'];
			}
			if (is_array($decoded_backup_data) && array_key_exists('backup_trigger_source', $decoded_backup_data)) {
				$backup_data_trigger_source = $decoded_backup_data['backup_trigger_source'];
			}
			if (is_array($decoded_backup_data) && array_key_exists('backup_taken', $decoded_backup_data)) {
				$backup_taken = $decoded_backup_data['backup_taken'];
			}

			//Only cache a file we could actually stat and decode - caching the
			//fallback values for an unreadable file would hide the problem behind
			//an empty comment on every later listing.
			if (is_array($decoded_backup_data) && $backup_file_size !== false && $backup_file_mtime !== false) {
				$metadata_cache[$backup_fullpath] = array(
					'size' => $backup_file_size,
					'mtime' => $backup_file_mtime,
					'backup_comment' => $backup_data_comment,
					'backup_trigger_source' => $backup_data_trigger_source,
					'blob_refs' => $backup_blob_refs,
					'backup_taken' => $backup_taken,
				);
				$metadata_cache_dirty = true;
			}

			unset($decoded_backup_data);
		}

		//When the backup was taken.  The backup's own backup_taken first: it is
		//UNIX time, so it says the same thing whatever the time zone.  The name
		//is local wall-clock time in the zone of the moment it was written, and
		//two names a time zone change apart do not even sort right -- after the
		//zone moves west every new backup's name is hours "older" than the last
		//one's, and pruning to the newest by this time deleted each new backup
		//as it was written.  Names also step a second forward for a backup that
		//lost the race for its second.  The name is only for a backup without
		//backup_taken (from before it was recorded, or not one of ours).
		$backup_date_time_obj = false;
		if (is_numeric($backup_taken) && intval($backup_taken) > 0) {
			$backup_date_time_obj = new DateTime('@' . intval($backup_taken));
			$backup_date_time_obj->setTimezone(new DateTimeZone(date_default_timezone_get()));
		}
		//Locate the last underscore, this appears before the date/time in the filename,
		//and extract everything after it - that will be the date time in full.
		$backup_date_time_pos = strrpos($backup_filename_clean, '_');
		if ($backup_date_time_obj === false && $backup_date_time_pos !== false) {
			$backup_date_time_str = substr($backup_filename_clean, $backup_date_time_pos + 1);
			//Insist on exactly the 14 digits we write, rather than letting
			//createFromFormat() have a lenient go at whatever is there and hand back
			//some other date.
			if (preg_match('/^\d{14}$/', $backup_date_time_str)) {
				$backup_date_time_obj = DateTime::createFromFormat('YmdHis', $backup_date_time_str);
			}
		}
		//A .json in this directory whose name carries no timestamp - one copied in
		//by hand, or renamed - used to be fatal here, because createFromFormat()
		//returns false and ->format() on false is an Error.  That took out the whole
		//listing, the Backups page with it, and every settings-change backup, since
		//those prune through this same function.  Fall back to the file's own mtime:
		//close enough to sort and display by, and it leaves the backup listed and
		//restorable instead of hidden.
		if ($backup_date_time_obj === false) {
			$backup_date_time_obj = new DateTime('@' . ($backup_file_mtime !== false ? $backup_file_mtime : time()));
			$backup_date_time_obj->setTimezone(new DateTimeZone(date_default_timezone_get()));
		}
		//Output it in this format date('D M d H:i:s T Y') so it's more human-readable
		$backup_date_time = $backup_date_time_obj->format('D M d H:i:s Y');
		$backup_date_time_unix = $backup_date_time_obj->format('U');

		$json_config_backup_filenames_clean[$backup_filename_clean] = array('backup_alternative_location' => $backup_alternative,
			'backup_filedirectory' => $backup_filepath,
			'backup_filename' => $backup_filename,
			'backup_comment' => $backup_data_comment,
			'backup_trigger_source' => $backup_data_trigger_source,
			'backup_time' => $backup_date_time,
			'backup_time_unix' => $backup_date_time_unix,
			'backup_blob_refs' => $backup_blob_refs
		);
	}

	//Drop entries for backups in this directory that have since been deleted, so
	//the cache cannot grow without bound.  Entries for other directories (the
	//alternate/USB location) belong to a different pass and are left alone.
	foreach (array_keys($metadata_cache) as $cached_path) {
		if (dirname($cached_path) === rtrim($source_directory, '/') &&
			!isset($json_config_backup_Data[basename($cached_path)])) {
			unset($metadata_cache[$cached_path]);
			$metadata_cache_dirty = true;
		}
	}

	if ($metadata_cache_dirty) {
		SaveBackupMetadataCache($metadata_cache);
	}

	return $json_config_backup_filenames_clean;
}

/**
 * Create JSON backup
 *
 * Generates a new JSON settings backup for all settings areas. If an alternate backup location has been
 * set, the backup is also copied to that location.
 *
 * @route POST /api/backups/configuration
 * @body "The describing comment to be added to the backup"
 * @response 200 Backup created successfully
 * ```json
 * {
 *   "success": true,
 *   "backup_file_path": "/home/fpp/media/config/backups/FPP_all-backup_v6_20230124212305.json",
 *   "copied_to_usb": true
 * }
 * ```
 */
function MakeJSONBackup()
{
	global $settings, $skipJSsettings,
		   $mediaDirectory, $playlistDirectory, $scriptDirectory, $settingsFile,
		   $skipHTMLCodeOutput,
		   $system_config_areas, $known_json_config_files, $known_ini_config_files,
		   $backup_errors, $backup_error_string, $backups_verbose_logging,
		   $fpp_backup_format_version, $fpp_major_version, $fpp_backup_prompt_download,
		   $fpp_backup_max_age, $fpp_backup_min_number_kept, $fpp_backup_max_plugin_backups_key,
		   $fpp_backup_location, $fpp_backup_location_alternate_drive;

	$trigger_source = null;

	//Get data out of the post data
	$input_data = file_get_contents('php://input');

	//Try JSON decode the input in case it's an array with extra data
	$input_data_decoded = json_decode($input_data, true);

	if (json_last_error() === JSON_ERROR_NONE) {
		// This endpoint never accepted a protect flag, but a caller migrating off
		// the backup page's form may still send one.  Refuse rather than return a
		// complete backup to something that asked for a redacted one.  Restoring an
		// existing protected backup is a separate path and still works.
		//Only a caller asking to be PROTECTED is refused.  protectSensitive:false
		//is asking for what it already gets, and 'protected' was never a field of
		//this request at all -- refusing on its presence invented a compatibility
		//surface that would one day reject a caller for a stray key.
		if (is_array($input_data_decoded) &&
			!empty($input_data_decoded['protectSensitive'])) {
			http_response_code(400);
			return json(array(
				'success' => false,
				'error' => "Protected backups are no longer supported. A backup now always contains the passwords, WiFi passphrase and tokens needed to restore this player. Omit 'protectSensitive' to take one. Restoring an existing protected backup still works.",
			));
		}

		// JSON is valid, get comment and trigger source
		$backup_comment = $input_data_decoded['backup_comment'];
		$trigger_source = $input_data_decoded['trigger_source'];
	} else {
		//It's just a string so it'll be just a comment
		//Get the backup comment out of the post data
		$backup_comment = $input_data;
	}

	$toUSBResult = false;

	//Include the FPP backup script
	require_once "../backup.php";

	//Create the backup and return the status
	$backup_creation_status = performBackup('all', false, $backup_comment, $trigger_source);

	if (array_key_exists('success', $backup_creation_status) && $backup_creation_status['success'] == true) {
		$toUSBResult = DoJsonBackupToUSB();
		if ($toUSBResult){
			$backup_creation_status['copied_to_usb'] = true;
		}else{
			$backup_creation_status['copied_to_usb'] = false;
		}
	} else {
		/* Handle error */
		error_log('MakeJSONBackup: Something went wrong trying to call backups API to make a settings backup. (' . json_encode(['result' => $backup_creation_status]));
		$backup_creation_status['copied_to_usb'] = false;
	}

	//Return the result which contains the success of the backup and the path which it was written to;
	return json($backup_creation_status);
}

/**
 * Get list of JSON backups on device
 *
 * Returns a list of JSON configuration files on a specified alternate storage device.
 * Available devices can be obtained from `/backups/devices`, or the currently configured device
 * is stored in the `jsonConfigBackupUSBLocation` setting.
 *
 * @route GET /api/backups/configuration/list/{DeviceName}
 * @response 200 List of JSON backup filenames on the device
 * ```json
 * [
 *   "FPP_all-backup_v6_20230114025351.json",
 *   "FPP_all-backup_v6_20230114025354.json",
 *   "FPP_all-backup_v6_20230114214459.json",
 *   "FPP_all-backup_v6_20230114215622.json"
 * ]
 * ```
 */
function GetAvailableJSONBackupsOnDevice(){
	global $SUDO, $settings;
	$deviceName = params('DeviceName');

	//Get the full directory path for the type of directory type we're processing
	$dir_jsonbackupsalternate = GetDirSetting('JsonBackupsAlternate');

	$result = DriveMountHelper($deviceName, 'read_directory_files', array($dir_jsonbackupsalternate, false, true), '/mnt/tmp', true, false, true);
	if (isset($result['error'])) {
		//The reason in place of the names, as GetAvailableBackupsOnDevice() does
		return json(array($result['error']));
	}
	$json_config_backup_filenames = $result['dirs'];

	//do some additional massaging of the data
	//Backup files only - the directory also holds the blob store subdirectory,
	//which is not a backup and must not be offered as one.
	$json_config_backup_filenames = array_values(array_filter(
		array_keys($json_config_backup_filenames),
		function ($name) {
			return str_ends_with(strtolower($name), '.json');
		}
	));

	return json($json_config_backup_filenames);
}

/**
 * Reads a backup and puts back what is stored out of line, see InlineBackupBlobs().
 *
 * A DriveMountHelper() callback: the blobs of a backup on a drive are on the drive
 * too, so they have to be read while it is mounted.
 *
 * @param string $fullPath Backup file.
 * @param string $blobDir  Where that backup's blobs live.
 * @return array 'exists', 'contents' (false if it can't be read or made whole) and 'error' (why not).
 */
function ReadWholeJsonBackup($fullPath, $blobDir)
{
	if (!file_exists($fullPath)) {
		return array('exists' => false, 'contents' => false, 'error' => 'File Not Found');
	}
	$raw = file_get_contents($fullPath);
	if ($raw === false) {
		return array('exists' => true, 'contents' => false, 'error' => 'the file could not be read from the device');
	}
	$error = '';
	$contents = InlineBackupBlobs($raw, $blobDir, $error);
	return array('exists' => true, 'contents' => $contents, 'error' => $error);
}

/**
 * Restores JSON backup
 *
 * Restores the specified JSON backup. `Directory` is either `JsonBackups` (local) or `JsonBackupsAlternate`
 * (configured alternate device). `GET /api/backups/configuration/list` can be used to obtain valid
 * directory and filename combinations.
 *
 * @route POST /api/backups/configuration/restore/{Directory}/{BackupFilename}
 * @body "all"
 * @response 200 Restore result
 * ```json
 * {
 *   "Success": true,
 *   "Message": {
 *     "success": true,
 *     "message": {
 *       "channelInputs": {
 *         "VALID_DATA": true,
 *         "ATTEMPT": true,
 *         "SUCCESS": true
 *       }
 *     }
 *   }
 * }
 * ```
 */
function RestoreJsonBackup(){
	global $SUDO, $settings, $skipJSsettings,
		   $mediaDirectory, $playlistDirectory, $scriptDirectory, $settingsFile, $scheduleFile, $fppDir,
		   $skipHTMLCodeOutput,
		   $system_config_areas, $known_json_config_files, $known_ini_config_files,
		   $backup_errors,$backup_error_string, $backups_verbose_logging,
		   $keepMasterSlaveSettings, $keepNetworkSettings, $uploadData_IsProtected, $settings_restored,
		   $network_settings_restored, $network_settings_restored_post_apply, $network_settings_restored_applied_ips,
		   $fpp_backup_format_version, $fpp_major_version, $fpp_backup_prompt_download,
		   $fpp_backup_max_age, $fpp_backup_min_number_kept,
		   $fpp_backup_location, $fpp_backup_location_alternate_drive,
		   $args;

	//Get the backup comment out of the post data
	$area_to_restore = file_get_contents('php://input');
	//Directory is either JsonBackups (matching $settings['configDirectory'] . "/backups/")
	// or JsonBackupsAlternate (using the device set in jsonConfigBackupUSBLocation, it's mounted to /mnt/tmp/, then backups are sourced from /mnt/tmp/config/backups)
	$restore_from_directory = params('Directory');
	//Filename of the backup to restore
	$restore_from_filename = params('BackupFilename');

	//Get the full directory path for the type of directory type we're processing
	$dir = GetDirSetting($restore_from_directory);
	$fullPath = "$dir/$restore_from_filename";

	$file_contents_decoded = null;
	$blob_error = '';
	$restore_status = array('Success' => 'Failed', 'Message' => '');

	//check that the area supplied is not empty, if so then assume we're restoring all araeas
	if (empty($area_to_restore)) {
		$area_to_restore = "all";
	}

	//Make sure the directory and filename are supplied
	if (isset($restore_from_directory) && isset($restore_from_filename)) {
		//Include the FPP backup script
		require_once "../backup.php";

		//Restore the backup and return the status
		//Read in the backup file and json_decode the contents
		if (strtolower($restore_from_directory) === 'jsonbackups') {
			//get load the file from the config directory
			$file_contents = file_get_contents($fullPath);

			if ($file_contents !== FALSE) {
				//Put back anything stored out of line before decoding - a restore
				//must see the whole backup.  See InlineBackupBlobs().
				$blob_error = '';
				$file_contents = InlineBackupBlobs($file_contents, GetBackupBlobDir($dir), $blob_error);
			}

			if ($file_contents !== FALSE) {
				//decode back into an array
				$file_contents_decoded = json_decode($file_contents, true);
			} else {
				//file_get_contents will return false if it couldn't read the file so
				$restore_status['Success'] = "Ok";
				$restore_status['Message'] = 'Backup File ' . $fullPath . ' could not be read.' .
					(!empty($blob_error) ? ' ' . $blob_error : '');
			}
		} else if ((strtolower($restore_from_directory) === 'jsonbackupsalternate')) {
			if (isset($settings['jsonConfigBackupUSBLocation']) && !empty($settings['jsonConfigBackupUSBLocation']) && strtolower($settings['jsonConfigBackupUSBLocation']) !== 'none') {
				//Mount and read the json backup from the jsonConfigBackupUSBLocation location
				//As above, rebuild the backup before decoding it
				$result = DriveMountHelper($settings['jsonConfigBackupUSBLocation'], 'ReadWholeJsonBackup', array($fullPath, GetBackupBlobDir($dir)), '/mnt/tmp', true, false, true);
				$file_contents = isset($result['error']) ? false : $result['dirs']['contents'];
				$blob_error = isset($result['error']) ? $result['error'] : $result['dirs']['error'];

				//If the file was read ok, $file_contents will be false if there was issue reading the file
				if ($file_contents !== FALSE) {
					//decode back into an array
					$file_contents_decoded = json_decode($file_contents, true);
				} else {
					//file_get_contents will return false if it couldn't read the file so
					$restore_status['Success'] = "Ok";
					$restore_status['Message'] = 'Backup File ' . $fullPath . ' could not be read.' .
						(!empty($blob_error) ? ' ' . $blob_error : '');
				}
			}
		}

		//The backup is there but can't be had whole: say why, doRestore() would call it invalid
		if (!empty($blob_error)) {
			$restore_status['Success'] = false;
			return json($restore_status);
		}

		//Perform the restore
		$restore_data = doRestore($area_to_restore, $file_contents_decoded, $restore_from_filename, true, true, 'api');

		$restore_status['Success'] = $restore_data['success'];
		$restore_status['Message'] = $restore_data['message'];
	} else {
		$restore_status['Success'] = "Error";
		$restore_status['Message'] = 'Supplied Directory or Filename is invalid';
	}

	//Return the result which contains the success of the backup and the path which it was written to;
	return json($restore_status);
}

/**
 * Download JSON backup
 *
 * Downloads a specific JSON backup. `Directory` is either `JsonBackups` (local) or `JsonBackupsAlternate`
 * (configured alternate device). `GET /api/backups/configuration/list` can be used to obtain valid
 * directories and filenames.
 *
 * @route GET /api/backups/configuration/{Directory}/{BackupFilename}
 * @response 200 Contents of the specified JSON Settings backup as a download.
 * ```json
 * {
 *   "key": "value"
 * }
 * ```
 *
 * @response 404 Returned when the requested file cannot be located on disk.
 * ```json
 * {
 *   "Status": "File Not Found",
 *   "file": "FPP_all-backup_v6_20230124210514.json",
 *   "dir": "JsonBackups"
 * }
 * ```
 */
function DownloadJsonBackup(){
	global $settings;

	$status = "File not found";
	$dirName = params("Directory");
	$fileName = params("BackupFilename");

	//Get the full directory path for the type of directory type we're processing
	$dir = GetDirSetting($dirName);
	$fullPath = "$dir/$fileName";

	if (strtolower($dirName) == "jsonbackups") {
		//Check if the file exists, we can use file_exists directly on the path for normal jsonhackups as it's going to be in the /home/fpp directory
		$fileExists = file_exists($fullPath);

		if ($fileExists) {
			//What leaves the box has to stand on its own, so put back anything
			//stored out of line - see InlineBackupBlobs().  A backup with nothing
			//stored out of line is streamed straight from disk as before.
			$blob_error = '';
			$outgoing = InlineBackupBlobs(file_get_contents($fullPath), GetBackupBlobDir($dir), $blob_error);

			if ($outgoing === false) {
				error_log("DownloadJsonBackup: cannot rebuild '$fullPath' - $blob_error");
				return json(array("Status" => "Unable to rebuild backup: " . $blob_error, "file" => $fileName, "dir" => $dirName));
			}

			//Content type will always be json so see the header
			header("Content-Type: application/json");
			header("Content-Disposition: attachment; filename=\"" . SanitizeDownloadFilename(basename($fileName)) . "\"");
			//No Content-Length: Apache drops a FastCGI reply's (see GetFileImpl)

			//Empty the output buffers
			ob_clean();
			flush();

			echo $outgoing;
		} else {
			$status = "File Not Found";
			return json(array("Status" => $status, "file" => $fileName, "dir" => $dirName));
		}
	} elseif (strtolower($dirName) == "jsonbackupsalternate") {
		//Use our DriveMountHelper to mount the specified USB drive and check if the file exists
		$fileExists = false;
		if (isset($settings['jsonConfigBackupUSBLocation']) && !empty($settings['jsonConfigBackupUSBLocation']) && strtolower($settings['jsonConfigBackupUSBLocation']) !== 'none') {
			//As above - the copy on the device carries its own blobs alongside it,
			//because copying backups there is an rsync of the whole directory.
			$result = DriveMountHelper($settings['jsonConfigBackupUSBLocation'], 'ReadWholeJsonBackup', array($fullPath, GetBackupBlobDir($dir)), '/mnt/tmp', true, false, true);
			if (isset($result['error'])) {
				return json(array("Status" => $result['error'], "file" => $fileName, "dir" => $dirName));
			}
			$fileExists = $result['dirs']['exists'];
			$outgoing = $result['dirs']['contents'];
			$blob_error = $result['dirs']['error'];
		}

		if ($fileExists) {
			if ($outgoing === false) {
				error_log("DownloadJsonBackup: cannot rebuild '$fullPath' - $blob_error");
				return json(array("Status" => "Unable to rebuild backup: " . $blob_error, "file" => $fileName, "dir" => $dirName));
			}

			//Content type will always be json so see the header
			header("Content-Type: application/json");
			header("Content-Disposition: attachment; filename=\"" . SanitizeDownloadFilename(basename($fileName)) . "\"");
			//No Content-Length: Apache drops a FastCGI reply's (see GetFileImpl)

			//Empty the output buffers
			ob_clean();
			flush();

			echo $outgoing;
		} else {
			$status = "File Not Found";
			return json(array("Status" => $status, "file" => $fileName, "dir" => $dirName));
		}
	}
}

/**
 * Delete JSON backup
 *
 * Deletes a specific JSON backup. `Directory` is either `JsonBackups` (local) or `JsonBackupsAlternate`
 * (configured alternate device). `GET /api/backups/configuration/list` can be used to obtain valid
 * directories and filenames.
 *
 * @route DELETE /api/backups/configuration/{Directory}/{BackupFilename}
 * @response 200 Backup deleted successfully
 * ```json
 * {
 *   "Status": "OK",
 *   "file": "FPP_all-backup_v6_20230124210514.json",
 *   "dir": "JsonBackupsAlternate"
 * }
 * ```
 */
function DeleteJsonBackup(){
	global $settings;

	$status = "File not found";
	$dirName = params("Directory");
	$fileName = params("BackupFilename");

	//Get the full directory path for the type of directory type we're processing
	$dir = GetDirSetting($dirName);
	$fullPath = "$dir/$fileName";

	$fileDeleted = false;
	$fileExists = false;
	$fileExists_alt = false;
	$dir_alt = $fullPath_alt = "";

	if (strtolower($dirName) == "jsonbackups") {
		//Check if the file exists, we can use file_exists directly on the path for normal jsonhackups as it's going to be in the /home/fpp/media directory
		$fileExists = file_exists($fullPath);

	} elseif (strtolower($dirName) == "jsonbackupsalternate") {
		//Use our DriveMountHelper to mount the specified USB drive and check if the file exists

		//Mount the drive and see if the file exists
		if (isset($settings['jsonConfigBackupUSBLocation']) && !empty($settings['jsonConfigBackupUSBLocation']) && strtolower($settings['jsonConfigBackupUSBLocation']) !== 'none') {
			$result = DriveMountHelper($settings['jsonConfigBackupUSBLocation'], 'file_exists', array($fullPath), '/mnt/tmp', true, false, true);
			if (isset($result['error'])) {
				//Leave the player's own copy too, or the backup would still be on the drive
				return json(array("Status" => $result['error'], "file" => $fileName, "dir" => $dirName));
			}
			$fileExists = $result['dirs'];
		}
	}

	if ($dir == "") {
		$status = "Invalid Directory";
	} else if (!($fileExists)) {
		$status = "File Not Found";
	} else {

		if (strtolower($dirName) == "jsonbackups") {
			//Check if the file exists, we can use unlink directly on the path for normal jsonhackups as it's going to be in the /home/fpp directory
			$fileDeleted = unlink($fullPath);
		} elseif (strtolower($dirName) == "jsonbackupsalternate") {
			//Use our DriveMountHelper to mount the specified USB drive and check if the file exists
			// Mount the drive and delete the file
			if (isset($settings['jsonConfigBackupUSBLocation']) && !empty($settings['jsonConfigBackupUSBLocation']) && strtolower($settings['jsonConfigBackupUSBLocation']) !== 'none') {
				$result = DriveMountHelper($settings['jsonConfigBackupUSBLocation'], 'unlink', array($fullPath), '/mnt/tmp', true, false, true);
				if (isset($result['error'])) {
					return json(array("Status" => $result['error'], "file" => $fileName, "dir" => $dirName));
				}
				$fileDeleted = $result['dirs'];
			}

			//ALSO check if the file exists in the /home/fpp/media location, because the backup we're deleting could have been copied to USB from location
			//and we want to delete it in both
			$dir_alt = GetDirSetting('JsonBackups');
			$fullPath_alt = "$dir_alt/$fileName";
			$fileExists_alt = file_exists($fullPath_alt);
			//If the file exists in /home/media then delete it also as we want to delete copies of the file in both locations
			//it will exist in both locations if a USB device is selected to copy backups to
			//Not if the drive's copy is still there, or can't be reached: this may be the last good one
			if($fileExists_alt == true && $fileDeleted){
				//delete it
				unlink($fullPath_alt);
			}
		}

		if ($fileDeleted) {
			$status = "OK";
		} else {
			$status = "Unable to delete file";
		}
	}

	return json(array("Status" => $status, "file" => $fileName, "dir" => $dirName));
}

/**
 * Comparison function to sort backup entries by `backup_time_unix` in descending order.
 *
 * @param array $a First backup entry.
 * @param array $b Second backup entry.
 * @return int Negative, zero, or positive.
 */
function sort_backup_time_asc($a, $b)
{
	$d = $b['backup_time_unix'] - $a['backup_time_unix'];
	//Taken in the same second: the later name was the one that stepped forward
	if ($d == 0) {
		return strcmp($b['backup_filename'], $a['backup_filename']);
	}
	return $d;
}

/**
 * Maps a `mount` command return code to a human-readable description.
 *
 * @param int $returnCode The numeric return code from the mount command.
 * @return string Human-readable status string.
 */
function MountReturnCodeMap($returnCode)
{
    if ($returnCode == 0) {
        return 'success';
    } else if ($returnCode == 1) {
        return 'incorrect invocation or permissions';
    } else if ($returnCode == 2) {
        return 'system error (out of memory, cannot fork, no more loop devices)';
    } else if ($returnCode == 4) {
        return 'internal mount bug';
    } else if ($returnCode == 8) {
        return 'user interrupt';
    } else if ($returnCode == 16) {
        return 'problems writing or locking /etc/mtab';
    } else if ($returnCode == 32) {
        return 'mount failure';
    } else if ($returnCode == 64) {
        return 'some mount succeeded';
    }
    return 'unkown';
}
?>
