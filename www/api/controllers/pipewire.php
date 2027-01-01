<?php
/////////////////////////////////////////////////////////////////////////////
// PipeWire Audio Groups & AES67 API Controller
//
// Manages audio output groups — collections of sound cards/channels that
// form combined PipeWire sinks. Each group becomes a combine-stream module
// instance with its own virtual sink node.
//
// Also manages multi-instance AES67 (audio-over-IP) configurations.
// Each AES67 instance becomes a PipeWire rtp-sink or rtp-source node
// that can be used standalone or as a member of an audio group.
//
// Config files:
//   $mediaDirectory/config/pipewire-audio-groups.json
//   $mediaDirectory/config/pipewire-aes67-instances.json
/////////////////////////////////////////////////////////////////////////////

require_once '../commandsocket.php';

/////////////////////////////////////////////////////////////////////////////
// Every context.objects entry PipeWire creates is mandatory by default: if one
// fails, the daemon aborts context creation and exits (234).  systemd restarts
// it, and because fpp-pipewire.service sets StartLimitIntervalSec=0 it never
// gives up -- so one un-openable object crash-loops the whole media stack
// forever, taking audio, video routing, AES67, Opus RTP and RTSP with it.
//
// That is not hypothetical for the adapters below.  They are backed by real
// hardware, which can be absent for reasons entirely outside FPP: a USB adapter
// unplugged between boots, a card another process already holds, or -- the case
// this was found on -- an HDMI monitor that is switched off, whose vc4 audio
// device is still registered in /proc/asound/cards but returns ENOTSUPP on open
// because the powered-down display supplies no ELD.  A show controller's HDMI
// monitor being off is the normal state, not a fault.
//
// nofail makes such a failure skip just that object: the node is not created,
// the reason is still logged, and everything else in the graph comes up.  The
// missing node is then visible on the Troubleshooting page rather than being
// inferred from a daemon that will not start.
//
// KEEP IN SYNC with kNoFailFlag in src/boot/FPPINIT_Audio.cpp, which generates
// the same confs at boot.
define('PW_NOFAIL_FLAG', 'flags = [ nofail ]');

// priority.session for the Simple-mode sink fppd plays to (the group marked
// activeGroup).  KEEP IN SYNC with kFppdSinkSessionPriority in
// src/boot/FPPINIT_Audio.cpp.
define('FPPD_SINK_SESSION_PRIORITY', 2000);

/////////////////////////////////////////////////////////////////////////////
// Helper: the request body for a volume setter.
// Normally these are reached as HTTP routes and read php://input, but they are
// also called directly (with an explicit body) by SystemSetAudio() in
// system.php when /api/system/volume is given a "target" -- that keeps all the
// group/member/input-group/routing node resolution in one place here rather
// than duplicating it there.
function pw_volume_body($override = null)
{
    if (is_array($override)) {
        return $override;
    }
    return json_decode(file_get_contents('php://input'), true);
}

/////////////////////////////////////////////////////////////////////////////
// Helper: read-modify-write a JSON config file under an exclusive lock, so
// concurrent saves can't lose each other's changes or tear the file (#3268).
// The file is re-read inside the lock; $mutate gets it decoded (null when
// missing or unparseable) by reference and returns true to write it.
// False when it wasn't saved, also when $mutate declined a file that doesn't
// parse; true when $mutate had nothing to change.
// When the lock or the atomic write can't be had (held over 5 s, root-owned
// directory) the change is still saved the old way, and logged.
// The lock lives in media/tmp, emptied at boot, out of config and backups.
function pw_json_lock_file($path)
{
    global $settings;
    return $settings['mediaDirectory'] . '/tmp/' . basename($path) . '.lock';
}

function pw_update_json_file($path, $mutate, $flags = JSON_PRETTY_PRINT)
{
    $lock = OpenExclusiveLock(pw_json_lock_file($path));
    if ($lock === false) {
        error_log("pw_update_json_file: cannot lock $path; saving unlocked");
    }
    try {
        $data = null;
        $damaged = false;
        if (file_exists($path)) {
            $raw = file_get_contents($path);
            $data = json_decode($raw, true);
            if ($data === null && json_last_error() !== JSON_ERROR_NONE && trim((string) $raw) !== '') {
                error_log("pw_update_json_file: $path is not valid JSON");
            }
            // Also one a power cut left empty or full of NULs
            $damaged = (json_last_error() !== JSON_ERROR_NONE);
        }
        $ok = true;
        if ($mutate($data)) {
            $json = json_encode($data, $flags);
            if ($json === false) {
                error_log("pw_update_json_file: cannot encode $path; not saved");
                $ok = false;
            } else if (!WriteFileAtomic($path, $json)) {
                $ok = (@file_put_contents($path, $json) !== false);
                if (!$ok) {
                    error_log("pw_update_json_file: cannot write $path; not saved");
                }
            }
        } else if ($damaged) {
            $ok = false;
        }
        return $ok;
    } finally {
        ReleaseExclusiveLock($lock);
    }
}

// The answer when a Save could not be written to its config file (logged
// above): nothing changed, so it is an error.
function pw_not_saved_response($path)
{
    http_response_code(500);
    return json(array("status" => "ERROR", "saved" => false, "message" => basename($path) . " could not be saved; see the PHP error log"));
}

// A level setter's $answer when its config file could not be written: it
// won't survive a restart.  200 with a status, as these setters answer their
// other failures, keeping $answer's fields; "warning" if it was set live
// ($applied), "ERROR" if nothing took.  "saved": false lets a page tell this
// apart from a level that only applies at the next Apply.
function pw_not_saved_warning($path, $answer, $applied)
{
    $answer["status"] = $applied ? "warning" : "ERROR";
    $answer["saved"] = false;
    $answer["message"] = ($applied ? "Set, but " : "Not set live, and ") . basename($path)
        . " could not be saved, so it won't survive a restart; see the PHP error log";
    return json($answer);
}

/////////////////////////////////////////////////////////////////////////////
// Helper: whether a node, by its name, is the stream that a combine-stream
// makes for a target.
// KEEP IN SYNC with isCombineStream() in src/boot/FPPINIT_Audio.cpp.
function pw_is_combine_stream($nodeName, $combineNodeName, $targetNodeName)
{
    // The whole name: "output.fpp_input_mix_..." is also how the streams of an
    // input group "Mix 2" begin.  A dot is in no combine-stream's own name.
    return $nodeName === $combineNodeName
        || strpos($nodeName, $combineNodeName . '.') === 0
        || $nodeName === 'output.' . $combineNodeName . '_' . $targetNodeName;
}

/////////////////////////////////////////////////////////////////////////////
// Helper: the internal streams a combine-stream creates for its targets.
//
// A routing path (input group -> output group) has no node of its own: it is
// the stream the input group's combine-stream creates towards that output
// group's sink, and that stream is where the path's level lives.
// module-combine-stream names those "output.<combine>_<target>"; earlier
// builds used "<combine>.<target>", so both are accepted, and the target is
// confirmed from node.target/target.object rather than trusted to the name.
//
// Returns array(nodeId => channelCount) for every matching stream.
function pw_find_combine_streams($objects, $combineNodeName, $targetNodeName)
{
    $found = array();
    if (!is_array($objects) || $combineNodeName === '' || $targetNodeName === '')
        return $found;

    foreach ($objects as $obj) {
        if (!isset($obj['type']) || $obj['type'] !== 'PipeWire:Interface:Node')
            continue;
        $props = isset($obj['info']['props']) ? $obj['info']['props'] : array();
        $nm = isset($props['node.name']) ? $props['node.name'] : '';
        $target = isset($props['node.target']) ? $props['node.target'] : '';
        $targetObj = isset($props['target.object']) ? $props['target.object'] : '';

        if (!pw_is_combine_stream($nm, $combineNodeName, $targetNodeName))
            continue;
        if ($target !== $targetNodeName && $targetObj !== $targetNodeName)
            continue;

        $found[$obj['id']] = pw_node_channel_count($obj);
    }

    return $found;
}

/////////////////////////////////////////////////////////////////////////////
// Helper: how many channels a node's volume array needs.  Taken from the
// channelVolumes it already reports so the replacement is the same length;
// stereo is the fallback for a node that reports nothing.
function pw_node_channel_count($obj)
{
    $params = isset($obj['info']['params']['Props']) ? $obj['info']['params']['Props'] : array();
    foreach ($params as $entry) {
        if (isset($entry['channelVolumes']) && is_array($entry['channelVolumes']) && !empty($entry['channelVolumes'])) {
            return count($entry['channelVolumes']);
        }
    }
    return 2;
}

/////////////////////////////////////////////////////////////////////////////
// Helper: set a live node's playback level, as a linear gain (1.0 = unity).
//
// channelVolumes, not channelmix.volume: channelmix.volume works as a
// create-stream property in the generated config, but setting it on a running
// node through pw-cli is accepted without error and changes nothing --
// measured on a combine-stream output, where 0.25 left the level where 1.0 put
// it while channelVolumes 0.25 attenuated it by exactly a quarter.
// channelVolumes is the same stage pactl drives, so it also reads back.
//
// The gain is linear here rather than a pactl percentage because that is what
// the generated config's channelmix.volume values are.  Those are not applied
// when the node is created either (PipeWire 1.4 keeps channelmix.volume as a
// node property and nothing more), so RestorePipeWireInputGroupVolumes() sets
// the saved levels this way once the stack is up.
function pw_set_node_volume_linear($nodeId, $linear, $channels = 2)
{
    global $SUDO;

    $linear = max(0.0, min(1.0, floatval($linear)));
    $channels = max(1, intval($channels));
    $vals = implode(', ', array_fill(0, $channels, round($linear, 4)));

    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp";
    $cmd = $SUDO . " " . $env . " timeout 5 pw-cli set-param " . intval($nodeId)
        . " Props '{ channelVolumes: [ $vals ] }' 2>&1";
    // A pw-cli killed by the timeout prints nothing: the exit code says so.
    $output = array();
    $ret = 0;
    exec($cmd, $output, $ret);

    return $ret === 0 && strpos(implode("\n", $output), 'Error') === false;
}

/////////////////////////////////////////////////////////////////////////////
// Helper: set controls of a running filter-chain, control name => value, on
// all of them at once.  They go in the Props' "params" list: PipeWire ignores
// a control given as a key of its own, without an error.
function pw_set_filter_controls($nodeId, $controls)
{
    global $SUDO;

    if (empty($controls))
        return true;
    $params = '';
    foreach ($controls as $name => $value) {
        $params .= " \"$name\" " . floatval($value);
    }
    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp";
    $output = array();
    $ret = 0;
    exec($SUDO . " " . $env . " timeout 5 pw-cli set-param " . intval($nodeId)
        . " Props " . escapeshellarg("{ params = [$params ] }") . " 2>&1", $output, $ret);

    return $ret === 0 && strpos(implode("\n", $output), 'Error') === false;
}

/////////////////////////////////////////////////////////////////////////////
// Helper: Stop fppd playback with a timeout to prevent deadlocks.
// Returns array('wasPlaying' => bool, 'playlist' => string, 'repeat' => bool,
// 'scheduledUntil' => time, 0 if not scheduled), for ResumeFppdPlayback().
// Uses stream context timeout so PHP doesn't hang if fppd's HTTP handler
// blocks during GStreamer pipeline teardown.
function StopFppdPlaybackSafe($timeoutSec = 3)
{
    $result = array('wasPlaying' => false, 'playlist' => '', 'repeat' => false, 'scheduledUntil' => 0);

    $ctx = stream_context_create(array('http' => array('timeout' => $timeoutSec)));
    $statusJson = @file_get_contents('http://localhost:32322/fppd/status', false, $ctx);
    if ($statusJson === false)
        return $result;

    $status = json_decode($statusJson, true);
    if (!is_array($status) || !isset($status['status']) || $status['status'] != 1)
        return $result;

    // A playlist's playback is what is stopped here, and resumed afterwards
    // by its name.  A sequence played on its own reports status 1 too, with
    // no playlist; Stop Now would not stop it, but would mark the last
    // playlist force-stopped for the scheduler, so it is left alone.
    $cp = isset($status['current_playlist']) ? $status['current_playlist'] : array();
    if (!isset($cp['playlist']) || $cp['playlist'] === '')
        return $result;

    $result['wasPlaying'] = true;
    $result['playlist'] = $cp['playlist'];
    $result['repeat'] = !empty($status['repeat_mode']);
    if (isset($status['scheduler']['status']) && $status['scheduler']['status'] === 'playing') {
        $result['scheduledUntil'] = intval($status['scheduler']['currentPlaylist']['actualEndTime'] ?? 0);
    }

    // Stop playback with timeout — if fppd hangs during GStreamer teardown
    // the context timeout prevents PHP from blocking forever.
    FppdCommand('Stop Now', array(), $timeoutSec * 1000, $timeoutSec);

    // Wait for fppd to release PipeWire streams
    usleep(500000);

    return $result;
}

/////////////////////////////////////////////////////////////////////////////
// Helper: Start the playlist that StopFppdPlaybackSafe() stopped, if any, from
// what it returned.  After RestartPipeWireStack(), which waits for fppd.
//
// A scheduled one is fppd's to start again as it comes back, and started from
// here it would no longer stop at its scheduled end.  But fppd doesn't start one
// that was started ahead of its time or extended past its end, or with the
// scheduler since disabled: one that still had time left is played through once.
function ResumeFppdPlayback($playback)
{
    if (!$playback['wasPlaying'] || empty($playback['playlist'])) {
        return;
    }
    $repeat = $playback['repeat'];
    if ($playback['scheduledUntil']) {
        if (WaitForFppdPlaying() || $playback['scheduledUntil'] <= time()) {
            return;
        }
        $repeat = false;
    } else {
        usleep(500000);
    }
    FppdCommand('Start Playlist', array($playback['playlist'], $repeat ? 'true' : 'false'), 5000, 5);
}

/////////////////////////////////////////////////////////////////////////////
// Helper: whether fppd starts playing by itself in the next few seconds.
function WaitForFppdPlaying($timeoutSec = 5)
{
    $deadline = time() + $timeoutSec;
    $ctx = stream_context_create(array('http' => array('timeout' => 1)));
    while (time() < $deadline) {
        $status = json_decode((string) @file_get_contents('http://localhost:32322/fppd/status', false, $ctx), true);
        if (!empty($status['status'])) {
            return true;
        }
        usleep(250000);
    }
    return false;
}

/////////////////////////////////////////////////////////////////////////////
// Helper: wait until fppd answers again after a restart.
//
// Callers that resume playback or push volumes immediately after restarting the
// stack would otherwise race a daemon that is still coming back, and their
// requests would be silently dropped.  Uses the same status endpoint
// StopFppdPlaybackSafe() probes.
//
// The old fppd still answers for a moment while it shuts down its outputs, so
// $restartedAt, the microtime(true) it was told to restart at, tells the two
// apart: the new one can't have been up for longer than that.
function WaitForFppdReady($restartedAt, $timeoutSec = 20)
{
    $deadline = time() + $timeoutSec;
    $ctx = stream_context_create(array('http' => array('timeout' => 1)));
    while (time() < $deadline) {
        $status = json_decode((string) @file_get_contents('http://localhost:32322/fppd/status', false, $ctx), true);
        if (is_array($status) && ($status['uptimeTotalSeconds'] ?? 0) <= microtime(true) - $restartedAt + 1) {
            return true;
        }
        usleep(250000);
    }
    return false;
}

/////////////////////////////////////////////////////////////////////////////
// Helper: restart the PipeWire daemons in dependency order, then bring fppd
// back on top of them.
//
// The fppd restart is not optional and not a separate concern: fppd cannot
// survive the daemons restarting under it.  The GStreamer PipeWire plugin
// caches its connection process-wide, so every later pipewiresink reuses a dead
// one -- the pipeline reports PLAYING, nothing is posted on the bus, and
// playback is silent with nothing logged.  Measured directly: after a bare
// daemon restart with fppd left alone, the card never opens and hw_ptr never
// advances; fppd's own preroll watchdog eventually notices and self-restarts,
// but only after three wedges of 15s each.  Restarting it here turns 45s of
// silent failure into a controlled restart.
//
// SendCommand('restart') rather than `systemctl restart fppd`: fppd re-execs
// itself, which is an equally fresh process image (it is what clears the cached
// connection), and it resumes a playlist it was running, which systemctl cannot.
// It also keeps the PID, so repeated applies do not burn the unit's start limit.
//
// Playback is deliberately NOT stopped here.  Callers that resume afterwards
// have to stop it themselves, because stopping is how they capture what to
// resume; doing it here as well would double-stop and lose that state.
//
// The saved levels are put back here too, for every caller: the restart
// rebuilds the output groups', buses' and routing paths' nodes at full level.
// $groups is the output groups the graph was generated from (an Apply of an
// in-memory Simple mode config); null reads the saved ones.
function RestartPipeWireStack($restartFppd = true, $groups = null)
{
    global $SUDO;

    $services = array();
    exec($SUDO . " /usr/bin/systemctl restart fpp-pipewire.service 2>&1", $o1, $r1);
    $services['fpp-pipewire'] = ($r1 === 0);
    usleep(500000);

    exec($SUDO . " /usr/bin/systemctl restart fpp-wireplumber.service 2>&1", $o2, $r2);
    $services['fpp-wireplumber'] = ($r2 === 0);

    // Wait for the PipeWire core socket before starting pulse, which depends on it.
    for ($i = 0; $i < 10; $i++) {
        if (file_exists('/run/pipewire-fpp/pipewire-0'))
            break;
        usleep(250000);
    }
    exec($SUDO . " /usr/bin/systemctl restart fpp-pipewire-pulse.service 2>&1", $o3, $r3);
    $services['fpp-pipewire-pulse'] = ($r3 === 0);

    // And for the PulseAudio compat socket: most callers run pactl-based volume
    // restores immediately after this.
    for ($i = 0; $i < 10; $i++) {
        if (file_exists('/run/pipewire-fpp/pulse/native'))
            break;
        usleep(250000);
    }

    if ($restartFppd) {
        $restartedAt = microtime(true);
        @SendCommand('restart');
        WaitForFppdReady($restartedAt);
    }

    RestorePipeWireGroupVolumes($groups);

    return $services;
}

/////////////////////////////////////////////////////////////////////////////
// Helper: Send a setting to fppd, tolerating a non-responsive daemon.
// Writes to the settings file (always works) then best-effort sends via
// the command socket (1-second timeout built into SendCommand).
function SetFppdSetting($key, $value)
{
    WriteSettingToFile($key, $value);
    // SendCommand may fail if fppd is deadlocked/restarting — that's OK
    // because fppd will read the setting from the file on next pipeline start.
    @SendCommand("SetSetting,$key,$value");
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/audio/services/restart
//
// Recovery action surfaced from the System Health page when the PipeWire
// health check is degraded. Bounces the three PipeWire systemd services and
// then restarts fppd so its in-process GStreamer pipelines reconnect to the
// freshly-started daemons.
//
// Order matters:
//   1. Quiesce fppd playback first, so it releases its pipewiresink client
//      before we yank PipeWire out from under an active pipeline (avoids the
//      non-idempotent GStreamer teardown path).
//   2. Restart pipewire -> wireplumber -> pipewire-pulse (pulse depends on the
//      pipewire core socket).
//   3. Restart fppd (full re-exec) to rebuild the media stack cleanly.
/** The answer of an endpoint that changes the PipeWire graph, where there is none. */
function PipeWireNotSupportedHere()
{
    http_response_code(400);
    return json(array("status" => "ERROR", "message" => "Not supported on this platform"));
}

function RestartPipeWireServices()
{
    global $settings;

    // The services only exist on real FPP platforms, not macOS dev boxes.
    if (PlatformHasNoPipeWire()) {
        return PipeWireNotSupportedHere();
    }

    // 1. Stop playback so fppd releases its PipeWire client cleanly.
    $playback = StopFppdPlaybackSafe();

    // 2/3. Restart the services in dependency order, then fppd on top of them.
    $services = RestartPipeWireStack();

    $allOk = $services['fpp-pipewire'] && $services['fpp-wireplumber'] && $services['fpp-pipewire-pulse'];

    return json(array(
        "status" => $allOk ? "OK" : "ERROR",
        "message" => $allOk
            ? "PipeWire services restarted and FPPD restart requested"
            : "One or more PipeWire services failed to restart",
        "services" => $services,
        "wasPlaying" => $playback['wasPlaying']
    ));
}

/////////////////////////////////////////////////////////////////////////////
// GET /api/pipewire/audio/groups
function GetPipeWireAudioGroups()
{
    global $settings;
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-audio-groups.json";

    if (file_exists($configFile)) {
        $data = json_decode(file_get_contents($configFile), true);
        if ($data === null) {
            $data = array("groups" => array());
        }
    } else {
        $data = array("groups" => array());
    }

    return json($data);
}

/////////////////////////////////////////////////////////////////////////////
// Helper: the 400 answer for groups of which two have names that make the same
// PipeWire node name, where the faders and routes of one would work the other
// one's; null if there are none.
function pw_same_name_response($groups)
{
    $names = array();
    foreach ($groups as $group) {
        $name = isset($group['name']) && is_string($group['name']) ? trim($group['name']) : '';
        if ($name === '')
            continue;
        $node = preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($group['name']));
        if (isset($names[$node])) {
            http_response_code(400);
            return json(array("status" => "ERROR", "message" => $names[$node] === $name
                ? "Two groups are named '$name'. Rename one of them."
                : "The names '" . $names[$node] . "' and '$name' are the same to PipeWire, where"
                . " capitals don't count and anything but the letters a-z and digits becomes _."
                . " Rename one of them."));
        }
        $names[$node] = $name;
    }
    return null;
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/audio/groups
function SavePipeWireAudioGroups()
{
    global $settings;
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-audio-groups.json";

    $data = file_get_contents('php://input');
    $decoded = json_decode($data, true);

    if ($decoded === null) {
        http_response_code(400);
        return json(array("status" => "ERROR", "message" => "Invalid JSON"));
    }

    // Validate structure
    if (!isset($decoded['groups']) || !is_array($decoded['groups'])) {
        http_response_code(400);
        return json(array("status" => "ERROR", "message" => "Missing 'groups' array"));
    }
    // Store names the way the generators will write them (PwConfSanitize()),
    // so node names derived from the saved names match the generated config.
    $decoded = PwConfSanitize($decoded);

    $refused = pw_same_name_response($decoded['groups']);
    if ($refused !== null)
        return $refused;

    // Assign IDs if missing
    $maxId = 0;
    foreach ($decoded['groups'] as &$group) {
        if (isset($group['id']) && $group['id'] > $maxId) {
            $maxId = $group['id'];
        }
    }
    unset($group);
    foreach ($decoded['groups'] as &$group) {
        if (!isset($group['id']) || $group['id'] <= 0) {
            $maxId++;
            $group['id'] = $maxId;
        }
    }
    unset($group);

    $saved = pw_update_json_file($configFile, function (&$cur) use ($decoded) {
        $cur = $decoded;
        return true;
    }, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES);
    if (!$saved)
        return pw_not_saved_response($configFile);

    // Trigger a JSON Configuration Backup
    GenerateBackupViaAPI('PipeWire audio groups were modified.');

    return json(array("status" => "OK", "data" => $decoded));
}

/////////////////////////////////////////////////////////////////////////////
// Save resolved nodeTargets (cardId => node name) into the audio groups file.
// Only the nodeTargets go back, onto the file as it is now: the caller's copy
// predates its card lookups, and writing it whole undid volume changes saved
// meanwhile (#3268).  Also used by scripts/regenerate_pipewire_groups.
function pw_store_node_targets($configFile, $resolvedCardMap)
{
    pw_update_json_file($configFile, function (&$fresh) use ($resolvedCardMap) {
        if (!is_array($fresh) || !isset($fresh['groups']) || !is_array($fresh['groups'])) {
            return false;
        }
        $dirty = false;
        foreach ($fresh['groups'] as &$grp) {
            if (!isset($grp['members']))
                continue;
            foreach ($grp['members'] as &$mbr) {
                $cid = isset($mbr['cardId']) ? $mbr['cardId'] : '';
                if (!empty($cid) && isset($resolvedCardMap[$cid])) {
                    if (!isset($mbr['nodeTarget']) || $mbr['nodeTarget'] !== $resolvedCardMap[$cid]) {
                        $mbr['nodeTarget'] = $resolvedCardMap[$cid];
                        $dirty = true;
                    }
                }
            }
            unset($mbr);
        }
        unset($grp);
        return $dirty;
    }, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES);
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/audio/groups/apply
// Generates PipeWire config files and restarts PipeWire services
function ApplyPipeWireAudioGroups($overrideData = null, $skipRestart = false)
{
    global $settings, $SUDO;

    // No graph to apply to: it would write config files, stop playback and
    // restart fppd for nothing.
    if (PlatformHasNoPipeWire()) {
        return PipeWireNotSupportedHere();
    }

    $configFile = $settings['mediaDirectory'] . "/config/pipewire-audio-groups.json";
    $useOverride = ($overrideData !== null);

    if ($useOverride) {
        $data = $overrideData;
    } else {
        if (!file_exists($configFile)) {
            return json(array("status" => "OK", "message" => "No audio groups configured"));
        }
        $raw = file_get_contents($configFile);
        if ($raw === false) { // nor is one that can't be read
            http_response_code(500);
            return json(array("status" => "ERROR", "message" => "pipewire-audio-groups.json could not be read; the current PipeWire configuration was left in place."));
        }
        $data = json_decode($raw, true);
        // A file that won't parse is not "no groups": clearing on it deleted
        // the user's working conf and their outputs with it (#3268).
        if ($data === null && json_last_error() !== JSON_ERROR_NONE && trim((string) $raw) !== '') {
            error_log("ApplyPipeWireAudioGroups: $configFile is not valid JSON; PipeWire config left as it was");
            http_response_code(500);
            return json(array("status" => "ERROR", "message" => "pipewire-audio-groups.json is not valid JSON; the current PipeWire configuration was left in place. Re-save the audio groups to fix it."));
        }
    }
    if ($data === null || !isset($data['groups']) || empty($data['groups'])) {
        // Remove any existing combine config
        $confPath = "/etc/pipewire/pipewire.conf.d/97-fpp-audio-groups.conf";
        if (file_exists($confPath)) {
            exec($SUDO . " rm -f " . escapeshellarg($confPath));
        }
        // Remove cached copy too
        $cachedConf = $settings['mediaDirectory'] . "/config/pipewire-audio-groups.conf";
        if (file_exists($cachedConf)) {
            unlink($cachedConf);
        }
        // Restart the stack to pick up the removal.  Stop playback first so fppd
        // releases its client cleanly; RestartPipeWireStack() brings fppd back.
        if (!$skipRestart) {
            $playbackState = StopFppdPlaybackSafe();
            RestartPipeWireStack();
            ResumeFppdPlayback($playbackState);
        }
        return json(array("status" => "OK", "message" => "Audio groups cleared, PipeWire restarted"));
    }

    // Generate PipeWire config
    $genResult = GeneratePipeWireGroupsConfig($data['groups'], true);
    $conf = $genResult['conf'];
    $resolvedCardMap = $genResult['cardNodeMap'];

    // Does this apply actually change the graph?
    //
    // PipeWire only reads these confs at startup, so a change means a stack
    // restart, which means stopping the show and restarting fppd.  An apply that
    // produces byte-identical config needs none of that -- and most do, because
    // Apply is pressed after looking at a page as often as after editing it.
    // Comparing here, before playback is stopped, means a no-op apply costs
    // nothing at all rather than a silent gap in the show.
    $graphUnchanged = ($conf === @file_get_contents("/etc/pipewire/pipewire.conf.d/97-fpp-audio-groups.conf"));

    // Store resolved PipeWire node names (nodeTarget) back into the JSON
    // so future regenerations (including boot-time) work even when
    // PipeWire hasn't enumerated all devices yet.  WirePlumber node names
    // are deterministic (based on USB VID/PID/serial), so they remain
    // valid across reboots and USB re-plugs.
    $jsonDirty = false;
    foreach ($data['groups'] as &$grp) {
        if (!isset($grp['members']))
            continue;
        foreach ($grp['members'] as &$mbr) {
            $cid = isset($mbr['cardId']) ? $mbr['cardId'] : '';
            if (!empty($cid) && isset($resolvedCardMap[$cid])) {
                $newTarget = $resolvedCardMap[$cid];
                if (!isset($mbr['nodeTarget']) || $mbr['nodeTarget'] !== $newTarget) {
                    $mbr['nodeTarget'] = $newTarget;
                    $jsonDirty = true;
                }
            }
        }
        unset($mbr);
    }
    unset($grp);
    if ($jsonDirty && !$useOverride) {
        pw_store_node_targets($configFile, $resolvedCardMap);
    }

    // Ensure directory exists
    exec($SUDO . " /bin/mkdir -p /etc/pipewire/pipewire.conf.d");

    // Simple PipeWire mode has no user-defined input groups — the simple
    // synthetic groups won't have ids matching the advanced input-groups
    // JSON, so skip input-groups regeneration and remove any leftover conf.
    if ($useOverride) {
        $igConfPath = "/etc/pipewire/pipewire.conf.d/96-fpp-input-groups.conf";
        if (file_exists($igConfPath)) {
            exec($SUDO . " rm -f " . escapeshellarg($igConfPath));
        }
        $cachedIgConf = $settings['mediaDirectory'] . "/config/pipewire-input-groups.conf";
        if (file_exists($cachedIgConf)) {
            @unlink($cachedIgConf);
        }
    } else {
        // Also regenerate input group config (96-) so it stays in sync
        $igFile = $settings['mediaDirectory'] . "/config/pipewire-input-groups.json";
        if (file_exists($igFile)) {
            $igData = json_decode(file_get_contents($igFile), true);
            if (is_array($igData) && isset($igData['inputGroups']) && !empty($igData['inputGroups'])) {
                $igConf = GeneratePipeWireInputGroupsConfig($igData['inputGroups'], $data['groups']);
                $igConfPath = "/etc/pipewire/pipewire.conf.d/96-fpp-input-groups.conf";
                // This conf is loaded at daemon startup too, so a change here
                // needs the restart just as much as a change to the 97 conf.
                if ($igConf !== @file_get_contents($igConfPath)) {
                    $graphUnchanged = false;
                }
                $igTmpFile = tempnam(sys_get_temp_dir(), 'fpp_pw_ig_');
                file_put_contents($igTmpFile, $igConf);
                exec($SUDO . " cp " . escapeshellarg($igTmpFile) . " " . escapeshellarg($igConfPath));
                exec($SUDO . " chmod 644 " . escapeshellarg($igConfPath));
                unlink($igTmpFile);
                file_put_contents($settings['mediaDirectory'] . "/config/pipewire-input-groups.conf", $igConf);
            }
        }
    }

    // Group membership decides the USB headroom in the boot-time sink conf too,
    // and that conf is loaded at daemon startup like the others, so a change
    // there needs the restart just as much as a change to 97.
    if (SyncBootAdapterUsbHeadroom($data['groups'], $SUDO)) {
        $graphUnchanged = false;
    }
    // ...and so does the graph clock, which follows whether anything is
    // playing to a sound card at all.
    if (SyncBootGraphClock($data['groups'], $SUDO,
        isset($settings['AES67GraphClockPriority']) && $settings['AES67GraphClockPriority'] == '1')) {
        $graphUnchanged = false;
    }

    // Write via temp file + sudo cp (directory is root-owned)
    $confPath = "/etc/pipewire/pipewire.conf.d/97-fpp-audio-groups.conf";
    $tmpFile = tempnam(sys_get_temp_dir(), 'fpp_pw_');
    file_put_contents($tmpFile, $conf);
    exec($SUDO . " cp " . escapeshellarg($tmpFile) . " " . escapeshellarg($confPath));
    exec($SUDO . " chmod 644 " . escapeshellarg($confPath));
    unlink($tmpFile);

    // Cache a copy in the media config directory so FPPINIT can restore it at boot
    $cachedConf = $settings['mediaDirectory'] . "/config/pipewire-audio-groups.conf";
    file_put_contents($cachedConf, $conf);

    // Install WirePlumber hook to prevent rogue default-target fallback links.
    // Without this, combine-stream output nodes can get linked to the default
    // sink (e.g. Sound Blaster) in addition to their intended filter-chain
    // targets, causing doubled audio.
    InstallWirePlumberFppLinkingHook($SUDO);

    // When called with $skipRestart=true (e.g. from a MediaBackend mode switch),
    // config files are already written; the caller backgrounds the service restarts
    // so the HTTP response returns immediately.  Write PipeWireSinkName to file
    // now so it is correct on the next fppd start — even before the restarted
    // PipeWire graph is up and SetFppdSetting can be called.
    if ($skipRestart) {
        if ($useOverride) {
            // Simple mode: no input groups, route directly to the first enabled output group.
            $simpleActiveGroup = isset($data['activeGroup']) ? $data['activeGroup'] : '';
            if (empty($simpleActiveGroup)) {
                foreach ($data['groups'] as $grp) {
                    if (isset($grp['enabled']) && $grp['enabled'] && !empty($grp['members'])) {
                        $simpleActiveGroup = "fpp_group_" . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($grp['name']));
                        break;
                    }
                }
            }
            if (!empty($simpleActiveGroup)) {
                WriteSettingToFile('PipeWireSinkName', $simpleActiveGroup);
            }
            // Clear any stale per-slot sink names from advanced mode.
            for ($s = 2; $s <= 5; $s++) {
                WriteSettingToFile("PipeWireSinkName_$s", '');
            }
        }
        return;
    }

    // Nothing PipeWire loads at startup has changed, so there is nothing for a
    // restart to pick up.  Leave the running graph and the show alone; the
    // volume restore below still runs, since that applies live.
    if ($graphUnchanged) {
        RestorePipeWireGroupVolumes($data['groups']);
        return json(array(
            "status" => "OK",
            "message" => "Audio groups already match the running graph; nothing to restart"
        ));
    }

    // Stop fppd playback before restarting PipeWire to avoid race conditions
    // where WirePlumber creates rogue links to orphaned streams during the
    // service restart window.  Uses timeout to prevent deadlock if fppd's
    // GStreamer teardown blocks on PipeWire.
    $playbackState = StopFppdPlaybackSafe(3);
    $wasPlaying = $playbackState['wasPlaying'];

    // Determine the PipeWire sink target BEFORE restarting PipeWire.
    // Write settings to file now so fppd reads them when it creates new
    // pipelines — even if fppd's command socket is temporarily unresponsive.
    $igSlotTargets = array();
    $igSlotGroupCount = array();
    $igSlotSourceIds = array();
    $igFile2 = $settings['mediaDirectory'] . "/config/pipewire-input-groups.json";
    // Simple mode has no input groups — route fppd streams direct to the
    // synthesised group sink. Skip the advanced input-groups lookup.
    if (!$useOverride && file_exists($igFile2)) {
        $igData2 = json_decode(file_get_contents($igFile2), true);
        if (is_array($igData2) && isset($igData2['inputGroups'])) {
            foreach ($igData2['inputGroups'] as $ig) {
                if (!isset($ig['enabled']) || !$ig['enabled'])
                    continue;
                if (!isset($ig['members']) || empty($ig['members']))
                    continue;
                $igNodeName2 = "fpp_input_" . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($ig['name']));
                foreach ($ig['members'] as $mbr) {
                    if (isset($mbr['type']) && $mbr['type'] === 'fppd_stream') {
                        $sourceId = isset($mbr['sourceId']) ? $mbr['sourceId'] : 'fppd_stream_1';
                        $slotNum = 1;
                        if (preg_match('/fppd_stream_(\d+)/', $sourceId, $m)) {
                            $slotNum = intval($m[1]);
                        }
                        if (!isset($igSlotGroupCount[$slotNum])) {
                            $igSlotGroupCount[$slotNum] = 0;
                        }
                        $igSlotGroupCount[$slotNum]++;
                        // First input group wins for single-group case
                        if (!isset($igSlotTargets[$slotNum])) {
                            $igSlotTargets[$slotNum] = $igNodeName2;
                            $igSlotSourceIds[$slotNum] = $sourceId;
                        }
                    }
                }
            }
            // Redirect to tee when a stream slot is claimed by multiple groups
            foreach ($igSlotGroupCount as $slotNum => $cnt) {
                if ($cnt > 1 && isset($igSlotSourceIds[$slotNum])) {
                    $sourceId = $igSlotSourceIds[$slotNum];
                    $igSlotTargets[$slotNum] = "fpp_tee_" . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($sourceId));
                }
            }
        }
    }

    // Write PipeWireSinkName to file BEFORE PipeWire restart
    if (!empty($igSlotTargets)) {
        $fppdTarget = isset($igSlotTargets[1]) ? $igSlotTargets[1] : '';
        if (!empty($fppdTarget)) {
            WriteSettingToFile('PipeWireSinkName', $fppdTarget);
        }
        for ($s = 2; $s <= 5; $s++) {
            $key = "PipeWireSinkName_$s";
            if (isset($igSlotTargets[$s])) {
                WriteSettingToFile($key, $igSlotTargets[$s]);
            }
        }
    } else {
        $activeGroup = isset($data['activeGroup']) ? $data['activeGroup'] : '';
        if (empty($activeGroup)) {
            foreach ($data['groups'] as $group) {
                if (isset($group['enabled']) && $group['enabled'] && !empty($group['members'])) {
                    $activeGroup = "fpp_group_" . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($group['name']));
                    break;
                }
            }
        }
        if (!empty($activeGroup)) {
            WriteSettingToFile('PipeWireSinkName', $activeGroup);
        }
    }

    // Restart the stack, and fppd with it.  fppd was NOT being restarted here,
    // which left it holding a dead PipeWire connection after every audio-groups
    // Apply -- silent playback with nothing logged, until its own preroll
    // watchdog gave up 45s later and restarted it anyway.  Playback was already
    // stopped above, and is resumed at the end of this function.  The restart
    // also restores the configured levels: WirePlumber may have restored stale
    // volume state.
    RestartPipeWireStack(true, $data['groups']);

    // Restore ALSA hardware mixer levels to 100% for every member card.
    // WirePlumber auto-detects ALSA devices and may restore saved volume
    // state that zeros the hardware mixer, even though our audio chain uses
    // the custom fpp_card sinks.  Setting the mixer to full here prevents
    // silent outputs after Apply / restart.
    foreach ($data['groups'] as $grp) {
        if (!isset($grp['enabled']) || !$grp['enabled'] || empty($grp['members']))
            continue;
        foreach ($grp['members'] as $mbr) {
            $cId = isset($mbr['cardId']) ? $mbr['cardId'] : '';
            if (empty($cId))
                continue;
            // Resolve ALSA card number and mixer controls from /proc/asound
            $cardLinks = glob('/proc/asound/card[0-9]*');
            foreach ($cardLinks as $cl) {
                $cNum = basename($cl);
                $cNum = preg_replace('/^card/', '', $cNum);
                $idLine = @file_get_contents("/proc/asound/card$cNum/id");
                if ($idLine !== false && trim($idLine) === $cId) {
                    // Set every playback mixer on this card to 100%
                    $mixers = array();
                    exec($SUDO . " amixer -c $cNum scontrols 2>/dev/null | cut -f2 -d\"'\"", $mixers);
                    foreach ($mixers as $mx) {
                        $mx = trim($mx);
                        if (!empty($mx) && stripos($mx, 'Mic') === false && stripos($mx, 'Capture') === false) {
                            exec($SUDO . " amixer -c $cNum sset " . escapeshellarg($mx) . " 100% 2>/dev/null");
                        }
                    }
                    break;
                }
            }
        }
    }

    // Set PipeWire default sink and push setting to fppd (best-effort)
    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp PULSE_RUNTIME_PATH=/run/pipewire-fpp/pulse";
    if (!empty($igSlotTargets)) {
        $fppdTarget = isset($igSlotTargets[1]) ? $igSlotTargets[1] : '';
        if (!empty($fppdTarget)) {
            exec($SUDO . " " . $env . " pactl set-default-sink " . escapeshellarg($fppdTarget) . " 2>&1");
            SetFppdSetting('PipeWireSinkName', $fppdTarget);
        }
        for ($s = 2; $s <= 5; $s++) {
            $key = "PipeWireSinkName_$s";
            if (isset($igSlotTargets[$s])) {
                SetFppdSetting($key, $igSlotTargets[$s]);
            }
        }
    } else {
        if (!empty($activeGroup)) {
            exec($SUDO . " " . $env . " pactl set-default-sink " . escapeshellarg($activeGroup) . " 2>&1");
            SetFppdSetting('PipeWireSinkName', $activeGroup);
        }
    }

    // Resume playback if it was active before the restart
    ResumeFppdPlayback($playbackState);

    return json(array(
        "status" => "OK",
        "message" => "Audio groups applied, PipeWire restarted"
            . ($wasPlaying ? ", playback resumed" : ""),
        "activeGroup" => !empty($igSlotTargets) ? (isset($igSlotTargets[1]) ? $igSlotTargets[1] : '') : (isset($activeGroup) ? $activeGroup : ''),
        "routedViaInputGroup" => !empty($igSlotTargets),
        "restartRequired" => true
    ));
}

/////////////////////////////////////////////////////////////////////////////
// GET /api/pipewire/audio/sinks
// Returns available PipeWire sinks (for volume control targets, etc.)
function GetPipeWireSinks()
{
    global $SUDO;

    $sinks = array();
    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp PULSE_RUNTIME_PATH=/run/pipewire-fpp/pulse";

    exec($SUDO . " " . $env . " pactl list sinks short 2>/dev/null", $output, $return_val);
    if (!$return_val && !empty($output)) {
        foreach ($output as $line) {
            $parts = preg_split('/\s+/', trim($line));
            if (count($parts) >= 2) {
                $sinks[] = array(
                    "index" => $parts[0],
                    "name" => $parts[1],
                    "driver" => isset($parts[2]) ? $parts[2] : "",
                    "format" => isset($parts[3]) ? $parts[3] : "",
                    "state" => isset($parts[4]) ? $parts[4] : ""
                );
            }
        }
    }

    return json($sinks);
}

/////////////////////////////////////////////////////////////////////////////
// Helper: Resolve an ALSA card ID (e.g. "S3", "vc4hdmi0") to its current
// card number by reading /proc/asound/<cardId> symlink.
// Returns the card number as int, or -1 if not found.
function ResolveCardIdToNumber($cardId)
{
    $symlink = "/proc/asound/" . $cardId;
    if (is_link($symlink)) {
        $target = readlink($symlink);
        // target is like "card0", "card1", etc.
        if ($target !== false && preg_match('/^card(\d+)$/', $target, $m)) {
            return intval($m[1]);
        }
    }
    // Fallback: scan /proc/asound/cards
    $cardsFile = @file_get_contents('/proc/asound/cards');
    if ($cardsFile) {
        // Format: " 0 [S3             ]: USB-Audio - ..."
        if (preg_match('/^\s*(\d+)\s*\[' . preg_quote($cardId, '/') . '\s/m', $cardsFile, $m)) {
            return intval($m[1]);
        }
    }
    return -1;
}

/////////////////////////////////////////////////////////////////////////////
// The sample rates the Audio Sample Rate setting can offer, lowest first.
function PipeWireCandidateRates()
{
    return array(44100, 48000, 88200, 96000, 176400, 192000);
}

/////////////////////////////////////////////////////////////////////////////
// The candidate rates an ALSA card really runs at, or null when that cannot be
// found out right now.
//
// Found by opening the card at each rate (PipeWireProbeFormatRate), not from
// `aplay --dump-hw-params`: that reports the unrefined capability space.  A
// McASP cape clocked from a 22.5792 MHz oscillator lists "RATE: [11025 176400]"
// yet only ever runs 44100, 88200 or 176400 -- a 48000 open is refined to 44100.
// Taking 48000 off that range pinned the card's adapter to a rate it cannot
// clock, and PipeWire then resampled every cycle.
//
// Each format is tried in turn until one opens at all, since some cards (USB
// interfaces) have no S16.  A card PipeWire is playing on is busy, every open
// fails, and the answer is null: unknown, not "no rates".  Known answers are
// cached in media/tmp, which is emptied at boot, so a swapped card is probed
// afresh.
function PipeWireCardRates($cardId)
{
    global $settings;
    if (!preg_match('/^[a-zA-Z0-9_]+$/', $cardId)) {
        return null;
    }
    $cacheFile = $settings['mediaDirectory'] . '/tmp/audio-card-rates.json';
    $cache = @json_decode(@file_get_contents($cacheFile), true);
    if (!is_array($cache)) {
        $cache = array();
    }
    if (isset($cache[$cardId]) && is_array($cache[$cardId])) {
        return $cache[$cardId];
    }
    $rates = null;
    foreach (array('S16LE', 'S32LE', 'S24_32LE', 'S24LE') as $fmt) {
        $found = array();
        $opened = false;
        foreach (PipeWireCandidateRates() as $r) {
            $got = PipeWireProbeFormatRate('hw:' . $cardId, $fmt, $r, 2);
            if ($got <= 0) {
                continue;
            }
            $opened = true;
            if ($got == $r) {
                $found[] = $r;
            }
        }
        if ($opened) {
            $rates = $found;
            break;
        }
    }
    if ($rates === null) {
        return null;
    }
    $cache[$cardId] = $rates;
    @file_put_contents($cacheFile, json_encode($cache));
    return $rates;
}

/////////////////////////////////////////////////////////////////////////////
// The Audio Sample Rate setting (AudioFormat) as a rate in Hz, 0 for Default.
// It is stored in Hz; the codes it used to store (1-3 for 44100, 4-6 for
// 48000, 7-9 for 96000) are folded at boot by fppinit, and read the same way
// here until then.
function AudioFormatSettingRate($value)
{
    $v = intval($value);
    if ($v >= 1 && $v <= 3) {
        return 44100;
    }
    if ($v >= 4 && $v <= 6) {
        return 48000;
    }
    if ($v >= 7 && $v <= 9) {
        return 96000;
    }
    return $v > 0 ? $v : 0;
}

/////////////////////////////////////////////////////////////////////////////
// The rate to open a card's adapter at: the requested rate if the card runs it,
// otherwise the lowest rate it does run, so the adapter matches the graph
// clock fppinit settles on (FPPINIT_Audio.cpp follows the selected card's
// achieved rate).  Returns $fallbackRate when the card cannot be probed.
function QueryAlsaCardBestRate($cardId, $allowedRates, $fallbackRate)
{
    $rates = PipeWireCardRates($cardId);
    if (empty($rates)) {
        return $fallbackRate;
    }
    if (in_array($fallbackRate, $rates)) {
        return $fallbackRate;
    }
    return min($rates);
}

/////////////////////////////////////////////////////////////////////////////
// Detect the maximum playback channel count an ALSA card supports, without
// opening the device.  Reading only the live-negotiated count from
// /proc hw_params just echoes however PipeWire happened to open the card
// (usually 2) and reads "closed" when idle, so it can never discover that a
// card is really multi-channel (issue #2620).
// Mirrors the boot-time detection in src/boot/FPPINIT_Audio.cpp.
function DetectAlsaCardMaxChannels($cardNum, $aplayLine, $isUsbCard)
{
    $channels = 2; // Default stereo

    // Live negotiated params — only meaningful while the device is open,
    // and only ever raises the count (a stereo negotiation on an 8ch card
    // must not mask capability info from the sources below).
    exec("cat /proc/asound/card$cardNum/pcm0p/sub0/hw_params 2>/dev/null", $hwOutput, $hwRet);
    if (!$hwRet && !empty($hwOutput)) {
        foreach ($hwOutput as $hwLine) {
            if (preg_match('/^channels:\s*(\d+)/', trim($hwLine), $chMatch)) {
                $channels = max($channels, intval($chMatch[1]));
            }
        }
    }
    unset($hwOutput);

    // USB cards: /proc/asound/cardN/stream0 lists every playback altset with
    // its exact channel count — full capability without opening the card.
    if ($isUsbCard) {
        $stream0 = @file_get_contents("/proc/asound/card$cardNum/stream0");
        if (!empty($stream0)) {
            $capturePos = strpos($stream0, "\nCapture:");
            $playSection = ($capturePos !== false) ? substr($stream0, 0, $capturePos) : $stream0;
            if (preg_match_all('/\bChannels:\s+(\d+)/', $playSection, $chMatches)) {
                foreach ($chMatches[1] as $ch) {
                    $channels = max($channels, intval($ch));
                }
            }
        }
    }

    // HDA codecs (HDMI etc.) publish max channels in /proc codec info.
    exec("cat /proc/asound/card$cardNum/codec* 2>/dev/null | grep -i 'max channels' | head -1", $codecOutput);
    if (!empty($codecOutput) && preg_match('/(\d+)/', $codecOutput[0], $chMatch)) {
        $channels = max($channels, intval($chMatch[1]));
    }
    unset($codecOutput);

    // Known multi-channel I2S cards whose drivers only advertise a continuous
    // channel range and expose none of the capability info above.
    $channels = max($channels, PipeWireCardChannelQuirk($aplayLine));

    return min($channels, 8); // cap at 7.1
}

/////////////////////////////////////////////////////////////////////////////
// Open the device in one PCM format and report the sample rate the driver
// actually settled on -- 0 if the format is unusable or the probe could not run.
//
// This has to be an open.  `aplay --dump-hw-params` reports the unrefined
// capability space and ignores both -f and -r, so a fixed-bit-clock I2S card
// (TI McASP driving a PCM5102A on a BeagleBone cape) lists "FORMAT: S16_LE
// S32_LE" and "RATE: [11025 44100]" while in fact only S16_LE reaches 44100:
// the bit clock is the constant, not the rate, so 32 bits/frame x 44100 ==
// 64 bits/frame x 22050.  Nothing in the advertised space shows that coupling.
//
// Feeding 8KB of zeros opens the device, negotiates, and exits in ~250ms.  The
// payload is silence, so nothing audible is emitted.
//
// Two different failures have to be told apart, and neither can be read off the
// banner: aplay prints "Playing raw data ..." from header() *before*
// set_params() negotiates anything, so it appears even for a format the card
// then rejects.  An unusable format exits non-zero ("Sample format non
// available"); a rate the driver refines to something else only warns
// ("rate is not accurate (requested = X, got = Y)") and still exits 0.  So:
// judge usability by exit status, and take the achieved rate from the warning.
// Keep in sync with achievedRateForFormat() in src/boot/FPPINIT_Audio.cpp.
function PipeWireProbeFormatRate($alsaPath, $pwFmt, $rate, $channels)
{
    $alsaFmt = array(
        'S32LE' => 'S32_LE',
        'S24_32LE' => 'S24_LE',
        'S24LE' => 'S24_3LE',
        'S16LE' => 'S16_LE',
    );
    if (!isset($alsaFmt[$pwFmt]))
        return 0;
    $rate = intval($rate) > 0 ? intval($rate) : 44100;
    $channels = intval($channels) > 0 ? intval($channels) : 2;
    $out = array();
    $rc = -1;
    exec('head -c 8192 /dev/zero | timeout 2 aplay -D ' . escapeshellarg($alsaPath)
        . ' -t raw -f ' . $alsaFmt[$pwFmt] . ' -r ' . $rate . ' -c ' . $channels . ' - 2>&1',
        $out, $rc);
    // Unverifiable (device busy, probe timed out, aplay missing).
    if ($rc !== 0)
        return 0;
    if (preg_match('/not accurate \(requested = \d+Hz, got = (\d+)Hz\)/i', implode("\n", $out), $m))
        return intval($m[1]);
    return $rate; // negotiated exactly what was asked for
}

/////////////////////////////////////////////////////////////////////////////
// Pick the widest PCM format in $fmtLine that costs no sample rate relative to
// S16LE when the card supports it.
//
// The question is NOT "does this format hold the rate we asked for".  A card can
// be unable to deliver the requested rate in ANY format -- an AM62x PCM5102A cape
// clocks no lower than 88200, so a 44100 request is refined upward for S16_LE and
// S32_LE alike.  Treating any refinement as a rejection there throws away S32 for
// a card that pays nothing to provide it.  Meanwhile the AM335x cape refines
// S32_LE from 44100 down to 22050 while S16_LE holds 44100 exactly, and taking
// S32 there is what makes PipeWire fail adapter creation, abort context creation,
// exit, and get restarted by systemd every few seconds forever (issue #2811).
//
// Both are the same rule once the comparison is made against what the fallback
// actually achieves rather than against what we asked for: widen only when it is
// free.  Keep in sync with bestFormatForRate() in src/boot/FPPINIT_Audio.cpp.
function PipeWireBestFormatForRate($fmtLine, $alsaPath, $rate, $channels)
{
    $wider = array('S32_LE' => 'S32LE', 'S24_LE' => 'S24_32LE', 'S24_3LE' => 'S24LE');
    $anyWider = false;
    foreach ($wider as $alsaName => $pwName) {
        if (strpos($fmtLine, $alsaName) !== false)
            $anyWider = true;
    }
    if (!$anyWider)
        return 'S16LE';
    $hasS16 = strpos($fmtLine, 'S16_LE') !== false;
    // If an advertised S16 baseline cannot be established, decline to widen.
    // Cards that do not advertise S16 must use one of their real formats.
    $baselineRate = $hasS16
        ? PipeWireProbeFormatRate($alsaPath, 'S16LE', $rate, $channels)
        : 0;
    if ($hasS16 && $baselineRate <= 0)
        return 'S16LE';
    $advertisedFallback = '';
    foreach ($wider as $alsaName => $pwName) {
        if (strpos($fmtLine, $alsaName) === false)
            continue;
        $advertisedFallback = $pwName;
        $achievedRate = PipeWireProbeFormatRate($alsaPath, $pwName, $rate, $channels);
        if ((!$hasS16 && $achievedRate > 0) ||
            ($hasS16 && $achievedRate >= $baselineRate))
            return $pwName;
    }
    return $hasS16 ? 'S16LE' : $advertisedFallback;
}

/////////////////////////////////////////////////////////////////////////////
// ALSA HW params for a card, as an aplay-style block.
//
// A device PipeWire already holds cannot be opened, so aplay returns nothing at
// all.  It is still readable through /proc, which reports what the hardware is
// running *right now* -- observed fact, and a better answer than the probe could
// give even if it could run.  Returns '' when the device is neither openable nor
// open (genuinely dead, e.g. HDMI with nothing connected).  $live is set true
// when the result came from /proc, which tells the caller the format is already
// established and must not be re-probed.
// Keep in sync with the same fallback in setupAudio(), src/boot/FPPINIT_Audio.cpp.
function PipeWireCardHwParams($cidSafe, $cardNum, &$live)
{
    $live = false;
    $out = shell_exec('timeout 2 aplay -D hw:' . escapeshellarg($cidSafe)
        . ' --dump-hw-params /dev/zero 2>&1 | head -40');
    if ($out !== null && strpos($out, 'HW Params') !== false)
        return $out;
    if ($cardNum < 0)
        return '';
    $procHw = @file_get_contents('/proc/asound/card' . intval($cardNum) . '/pcm0p/sub0/hw_params');
    if ($procHw === false || $procHw === '' || strpos($procHw, 'closed') !== false)
        return '';
    $fmt = 'S16_LE';
    $ch = '2';
    if (preg_match('/format:\s*(\S+)/', $procHw, $m))
        $fmt = $m[1];
    if (preg_match('/channels:\s*(\d+)/', $procHw, $m))
        $ch = $m[1];
    $live = true;
    return "HW Params of device (busy — synthesised from /proc)\nFORMAT:  $fmt\nCHANNELS: $ch\n";
}

/////////////////////////////////////////////////////////////////////////////
// Quirk table for multi-channel I2S cards whose drivers advertise only a
// continuous channel range (e.g. "[2 8]"), which the conservative non-USB
// heuristics clamp to stereo (issue #2620).  $cardDesc is any descriptive
// text for the card (aplay -l line, /proc/asound/cards entry, card name).
// Returns the minimum channel count the card must be configured with, or 0.
// Keep in sync with quirkMinChannelsForCard() in src/boot/FPPINIT_Audio.cpp.
function PipeWireCardChannelQuirk($cardDesc)
{
    $quirks = array(
        'hifiberry_dac8x' => 8, // HiFiBerry DAC8x / Raspiaudio 8xOUT: 4x stereo DACs on one I2S bus
    );
    $descLc = strtolower($cardDesc);
    foreach ($quirks as $needle => $qch) {
        if (strpos($descLc, $needle) !== false) {
            return $qch;
        }
    }
    return 0;
}

/////////////////////////////////////////////////////////////////////////////
// GET /api/pipewire/audio/cards
// Returns available ALSA cards with channel info for group membership UI.
// Uses stable ALSA card IDs (from /proc/asound/) as primary identifiers
// instead of card numbers which can change between reboots.
function GetPipeWireAudioCards()
{
    global $SUDO, $settings;

    $cards = array();

    // User-defined sound card aliases (issue #2586) keyed by ALSA card ID
    $audioCardAliases = LoadAudioCardAliases();

    // Query running PipeWire sinks to map to actual node names
    $pwSinkNames = array(); // substring -> full node name
    $pwEnv = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp PULSE_RUNTIME_PATH=/run/pipewire-fpp/pulse";
    exec($SUDO . " " . $pwEnv . " pactl list sinks short 2>/dev/null", $sinkLines);
    if (!empty($sinkLines)) {
        foreach ($sinkLines as $sl) {
            $sp = preg_split('/\s+/', trim($sl));
            if (count($sp) >= 2) {
                $sName = $sp[1];
                // Index by identifiable substrings: e.g. alsa_output.usb-Creative_...
                // Extract the middle portion after "alsa_output."
                if (preg_match('/^alsa_output\.(.+?)\.[^.]+$/', $sName, $sm)) {
                    $pwSinkNames[$sm[1]] = $sName;
                }
                // Also index by full name for fpp_card patterns
                if (preg_match('/alsa_output\.(fpp_card\d+)/', $sName, $sm)) {
                    $pwSinkNames[$sm[1]] = $sName;
                }
            }
        }
    }
    unset($sinkLines);

    // Build a map of PipeWire card identifier -> best output profile name
    // This lets us derive expected sink names for cards without active sinks
    // Card name: alsa_card.{identifier}  ->  Sink name: alsa_output.{identifier}.{profile}
    $pwCardProfiles = array(); // identifier -> profile name (e.g. "hdmi-stereo", "analog-stereo")
    $cardOutput = array();
    exec($SUDO . " " . $pwEnv . " pactl list cards 2>/dev/null", $cardOutput);
    $currentCardId = '';
    $currentProfiles = array();
    $currentCardBusPath = '';
    foreach ($cardOutput as $cline) {
        if (preg_match('/^\s+Name:\s+alsa_card\.(.+)/', $cline, $cm)) {
            // Save previous card's profiles
            if ($currentCardId !== '' && !empty($currentProfiles)) {
                $pwCardProfiles[$currentCardId] = $currentProfiles;
            }
            $currentCardId = trim($cm[1]);
            $currentProfiles = array();
            $currentCardBusPath = '';
        }
        // Track bus path for type detection
        if (preg_match('/device\.bus_path\s*=\s*"(.+)"/', $cline, $bm)) {
            $currentCardBusPath = trim($bm[1]);
        }
        // Collect output profiles: "output:hdmi-stereo: Digital Stereo (HDMI) Output (sinks: 1, ...)"
        if (preg_match('/^\s+output:([^\s:]+).*\(sinks:\s*(\d+)/', $cline, $pm)) {
            if (intval($pm[2]) > 0) {
                $currentProfiles[] = $pm[1];
            }
        }
        // If card has pro-audio but no output: profiles (e.g. disconnected HDMI),
        // infer a profile from the bus path / card identifier
        if (preg_match('/^\s+Active Profile:\s+(.+)/', $cline, $am)) {
            if (empty($currentProfiles) && !empty($currentCardId)) {
                // HDMI cards: bus path contains ".hdmi" -> would be hdmi-stereo when connected
                if (preg_match('/\.hdmi$/', $currentCardId) || preg_match('/\.hdmi$/', $currentCardBusPath)) {
                    $currentProfiles[] = 'hdmi-stereo';
                }
                // USB/analog cards would typically be analog-stereo
                elseif (preg_match('/^usb-/', $currentCardId)) {
                    $currentProfiles[] = 'analog-stereo';
                }
            }
        }
    }
    if ($currentCardId !== '' && !empty($currentProfiles)) {
        $pwCardProfiles[$currentCardId] = $currentProfiles;
    }
    unset($cardOutput);

    $playbackDevices = GetAlsaPcmDevices('playback');

    // Build by-path and by-id lookup tables for stable hardware identifiers
    $byPathMap = array();  // controlCN -> path string
    $byIdMap = array();    // controlCN -> id string
    exec("ls -la /dev/snd/by-path/ 2>/dev/null", $pathOutput);
    if (!empty($pathOutput)) {
        foreach ($pathOutput as $pline) {
            // lrwxrwxrwx 1 root root 12 Jan  9 15:08 platform-xhci-hcd.1-usb-0:1:1.0 -> ../controlC0
            if (preg_match('/([^\s]+)\s+->\s+\.\.\/controlC(\d+)/', $pline, $pm)) {
                $byPathMap['controlC' . $pm[2]] = $pm[1];
            }
        }
    }
    unset($pathOutput);
    exec("ls -la /dev/snd/by-id/ 2>/dev/null", $idOutput);
    if (!empty($idOutput)) {
        foreach ($idOutput as $iline) {
            if (preg_match('/([^\s]+)\s+->\s+\.\.\/controlC(\d+)/', $iline, $im)) {
                $byIdMap['controlC' . $im[2]] = $im[1];
            }
        }
    }
    unset($idOutput);

    // Build direct alsa-card-number → PipeWire-node-name map via pw-dump.
    // This is more reliable than by-id/by-path heuristics for identical USB
    // cards where Linux only assigns one by-id symlink (e.g. two ICUSBAUDIO7D
    // get one by-id entry pointing to one of them, leaving the other unresolvable).
    $pwSinkByAlsaCardNum = array(); // alsa card number (int) => PW sink node name
    $pwSinkByAlsaId = array(); // ALSA card ID string => PW sink node name (for fpp_alsa_* sinks)
    $pwChannelsByNodeName = array(); // PW sink node name => configured channel count
    $pwDumpOutput = shell_exec($SUDO . ' ' . $pwEnv . ' pw-dump 2>/dev/null');
    if ($pwDumpOutput) {
        $pwObjects = json_decode($pwDumpOutput, true);
        if (is_array($pwObjects)) {
            foreach ($pwObjects as $pwObj) {
                $pwProps = isset($pwObj['info']['props']) ? $pwObj['info']['props'] : null;
                if (!$pwProps)
                    continue;
                $pwClass = isset($pwProps['media.class']) ? $pwProps['media.class'] : '';
                if ($pwClass !== 'Audio/Sink')
                    continue;
                $pwName = isset($pwProps['node.name']) ? $pwProps['node.name'] : '';
                if ($pwName === '')
                    continue;
                if (isset($pwProps['audio.channels'])) {
                    $pwChannelsByNodeName[$pwName] = intval($pwProps['audio.channels']);
                }
                // Strategy 1: WirePlumber-created sinks have alsa.card property
                $pwAlsaCard = isset($pwProps['alsa.card']) ? strval($pwProps['alsa.card']) : '';
                if ($pwAlsaCard !== '') {
                    $pwCardNumInt = intval($pwAlsaCard);
                    // Prefer non-fpp_fx sinks (raw card sinks over filter-chain nodes)
                    if (
                        !isset($pwSinkByAlsaCardNum[$pwCardNumInt]) ||
                        strpos($pwName, 'fpp_fx') === false
                    ) {
                        $pwSinkByAlsaCardNum[$pwCardNumInt] = $pwName;
                    }
                }
                // Strategy 2: FPP-created sinks (fpp_alsa_{cardIdNorm} or legacy
                // alsa_output.fpp_card{N}) — resolve via api.alsa.path or name pattern.
                if (strpos($pwName, 'fpp_alsa_') === 0) {
                    // Resolve card number from api.alsa.path (e.g. "hw:S3" → card 5)
                    $fppAlsaPath = isset($pwProps['api.alsa.path']) ? $pwProps['api.alsa.path'] : '';
                    if (preg_match('/^hw:(.+)$/', $fppAlsaPath, $hwM)) {
                        $fppCardNum = ResolveCardIdToNumber(trim($hwM[1]));
                        if ($fppCardNum >= 0) {
                            $pwSinkByAlsaCardNum[$fppCardNum] = $pwName;
                        }
                    }
                } elseif (preg_match('/^alsa_output\.fpp_card(\d+)$/', $pwName, $fppMatch)) {
                    $pwCardNumInt = intval($fppMatch[1]);
                    // Legacy FPP sinks take priority
                    $pwSinkByAlsaCardNum[$pwCardNumInt] = $pwName;
                }
                // Strategy 3: FPP-created ALSA adapter sinks (fpp_alsa_*) have
                // api.alsa.path = "hw:{cardId}" — index by ALSA card ID so we
                // can resolve them in the per-card loop below.
                if (strpos($pwName, 'fpp_alsa_') === 0) {
                    $alsaPath = isset($pwProps['api.alsa.path']) ? $pwProps['api.alsa.path'] : '';
                    if (preg_match('/^hw:(.+)$/', $alsaPath, $hwMatch)) {
                        $pwSinkByAlsaId[trim($hwMatch[1])] = $pwName;
                    }
                }
            }
        }
    }

    if (!empty($playbackDevices)) {
        $seenCards = array();
        foreach ($playbackDevices as $pcmDevice) {
            // The line `aplay -l` prints for it: the USB and channel-quirk
            // checks below match on its text.
            $line = AlsaPcmDeviceLine($pcmDevice);
            $cardNum = $pcmDevice['cardNum'];
            $cardId = $pcmDevice['cardId'];
            $cardName = $pcmDevice['cardName'];
            $deviceNum = $pcmDevice['deviceNum'];
            $deviceId = $pcmDevice['deviceId'];
            $deviceName = $pcmDevice['deviceName'];

            if (!isset($seenCards[$cardId])) {
                $seenCards[$cardId] = true;

                // Get channel info for this card
                $channelInfo = array();
                exec($SUDO . " amixer -c $cardNum scontrols 2>/dev/null | cut -f2 -d\"'\"", $mixerOutput, $mixerRet);
                if (!$mixerRet && !empty($mixerOutput)) {
                    foreach ($mixerOutput as $mixer) {
                        $channelInfo[] = trim($mixer);
                    }
                }
                unset($mixerOutput);

                $isUsbCard = strpos($line, 'USB Audio') !== false;
                $channels = DetectAlsaCardMaxChannels($cardNum, $line, $isUsbCard);

                // Stable identifiers
                $controlKey = 'controlC' . $cardNum;
                $byPath = isset($byPathMap[$controlKey]) ? $byPathMap[$controlKey] : '';
                $byId = isset($byIdMap[$controlKey]) ? $byIdMap[$controlKey] : '';

                // Resolve actual PipeWire sink node name
                $pwNodeName = '';
                // Determine the PipeWire card identifier for this ALSA card
                $pwCardIdentifier = '';

                // PRIMARY: pw-dump alsa.card → node.name mapping.
                // Most reliable for identical USB cards where by-id symlinks
                // may only exist for one of the two devices.
                if (isset($pwSinkByAlsaCardNum[intval($cardNum)])) {
                    $pwNodeName = $pwSinkByAlsaCardNum[intval($cardNum)];
                }

                // FALLBACK: by-id / by-path heuristics (for cards not resolved above)
                if (empty($pwNodeName)) {
                    if ($byId && isset($pwSinkNames[$byId])) {
                        $pwNodeName = $pwSinkNames[$byId];
                        $pwCardIdentifier = $byId;
                    } elseif ($byPath) {
                        // Strip trailing -audio if present for matching
                        $byPathBase = preg_replace('/-audio$/', '', $byPath);
                        if (isset($pwSinkNames[$byPathBase])) {
                            $pwNodeName = $pwSinkNames[$byPathBase];
                            $pwCardIdentifier = $byPathBase;
                        } elseif (isset($pwSinkNames[$byPath])) {
                            $pwNodeName = $pwSinkNames[$byPath];
                            $pwCardIdentifier = $byPath;
                        } else {
                            $pwCardIdentifier = $byPathBase;
                        }
                    }
                    // Fallback: try fpp_card pattern
                    if (empty($pwNodeName) && isset($pwSinkNames['fpp_card' . $cardNum])) {
                        $pwNodeName = $pwSinkNames['fpp_card' . $cardNum];
                    }
                    // Fallback: try fpp_alsa_* adapter by ALSA card ID
                    if (empty($pwNodeName) && isset($pwSinkByAlsaId[$cardId])) {
                        $pwNodeName = $pwSinkByAlsaId[$cardId];
                    }
                    // If still no active sink, derive expected sink name from PipeWire card profiles
                    // Card: alsa_card.{id} -> Sink: alsa_output.{id}.{profile}
                    if (empty($pwNodeName) && !empty($pwCardIdentifier) && isset($pwCardProfiles[$pwCardIdentifier])) {
                        $profiles = $pwCardProfiles[$pwCardIdentifier];
                        if (!empty($profiles)) {
                            $pwNodeName = 'alsa_output.' . $pwCardIdentifier . '.' . $profiles[0];
                        }
                    }
                }

                // The resolved PipeWire sink knows how many channels the
                // adapter was configured with (boot-time detection in
                // FPPINIT_Audio.cpp) — trust it when it exceeds what we
                // detected here without opening the device.
                if (!empty($pwNodeName) && isset($pwChannelsByNodeName[$pwNodeName])) {
                    $channels = max($channels, min($pwChannelsByNodeName[$pwNodeName], 8));
                }

                $cards[] = array(
                    "cardNum" => intval($cardNum),
                    "cardId" => $cardId,
                    "cardName" => $cardName,
                    "device" => intval($deviceNum),
                    "deviceName" => $deviceName,
                    "channels" => $channels,
                    "mixerControls" => $channelInfo,
                    "alsaPath" => "hw:" . $cardNum,
                    "byPath" => $byPath,
                    "byId" => $byId,
                    "pwNodeName" => $pwNodeName,
                    "alias" => isset($audioCardAliases[$cardId]) ? $audioCardAliases[$cardId] : ""
                );
            }
        }
    }

    // --- Also include AES67 virtual sinks as selectable cards ---
    $aes67File = $settings['mediaDirectory'] . "/config/pipewire-aes67-instances.json";
    if (file_exists($aes67File)) {
        $aes67Data = json_decode(file_get_contents($aes67File), true);
        if ($aes67Data && isset($aes67Data['instances']) && is_array($aes67Data['instances'])) {
            foreach ($aes67Data['instances'] as $inst) {
                if (!isset($inst['enabled']) || !$inst['enabled'])
                    continue;
                $mode = isset($inst['mode']) ? $inst['mode'] : 'send';
                // Only sinks (send mode) can be used as group members
                if ($mode !== 'send' && $mode !== 'both')
                    continue;

                $nodeSafeName = 'aes67_' . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($inst['name']));
                $sinkNodeName = $nodeSafeName . '_send';
                $instChannels = isset($inst['channels']) ? intval($inst['channels']) : 2;

                // Try to find actual PipeWire node name from running sinks
                $pwNodeName = '';
                if (!empty($sinkLines)) {
                    // sinkLines may have been unset, so re-query
                }
                // Search the running sinks for this node
                $sinkSearch = array();
                exec($SUDO . " " . $pwEnv . " pactl list sinks short 2>/dev/null | grep " . escapeshellarg($sinkNodeName), $sinkSearch);
                if (!empty($sinkSearch)) {
                    $sp = preg_split('/\s+/', trim($sinkSearch[0]));
                    if (count($sp) >= 2)
                        $pwNodeName = $sp[1];
                }

                $cards[] = array(
                    "cardNum" => -1,
                    "cardId" => 'aes67_' . $inst['id'],
                    "cardName" => $inst['name'] . ' (AES67 Send)',
                    "device" => 0,
                    "deviceName" => "AES67 RTP Sink",
                    "channels" => $instChannels,
                    "mixerControls" => array(),
                    "alsaPath" => "",
                    "byPath" => "",
                    "byId" => "",
                    "pwNodeName" => !empty($pwNodeName) ? $pwNodeName : $sinkNodeName,
                    "isAES67" => true,
                    "aes67InstanceId" => $inst['id'],
                    "multicastIP" => isset($inst['multicastIP']) ? $inst['multicastIP'] : '',
                    "port" => isset($inst['port']) ? $inst['port'] : 5004
                );
            }
        }
    }

    // --- Also include Opus RTP virtual sinks as selectable cards ---
    $opusFile = $settings['mediaDirectory'] . "/config/pipewire-opus-rtp-instances.json";
    if (file_exists($opusFile)) {
        $opusData = json_decode(file_get_contents($opusFile), true);
        if ($opusData && isset($opusData['instances']) && is_array($opusData['instances'])) {
            foreach ($opusData['instances'] as $inst) {
                if (!isset($inst['enabled']) || !$inst['enabled'])
                    continue;
                $mode = isset($inst['mode']) ? $inst['mode'] : 'send';
                if ($mode !== 'send' && $mode !== 'both')
                    continue;

                $nodeSafeName = 'opusrtp_' . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($inst['name']));
                $sinkNodeName = $nodeSafeName . '_send';
                $instChannels = isset($inst['channels']) ? intval($inst['channels']) : 2;

                $pwNodeName = '';
                $sinkSearch = array();
                exec($SUDO . " " . $pwEnv . " pactl list sinks short 2>/dev/null | grep " . escapeshellarg($sinkNodeName), $sinkSearch);
                if (!empty($sinkSearch)) {
                    $sp = preg_split('/\s+/', trim($sinkSearch[0]));
                    if (count($sp) >= 2)
                        $pwNodeName = $sp[1];
                }

                $cards[] = array(
                    "cardNum" => -1,
                    "cardId" => 'opusrtp_' . $inst['id'],
                    "cardName" => $inst['name'] . ' (Opus RTP Send)',
                    "device" => 0,
                    "deviceName" => "Opus RTP Sink",
                    "channels" => $instChannels,
                    "mixerControls" => array(),
                    "alsaPath" => "",
                    "byPath" => "",
                    "byId" => "",
                    "pwNodeName" => !empty($pwNodeName) ? $pwNodeName : $sinkNodeName,
                    "isOpusRTP" => true,
                    "opusrtpInstanceId" => $inst['id'],
                    "destIP" => isset($inst['destIP']) ? $inst['destIP'] : '',
                    "port" => isset($inst['port']) ? $inst['port'] : 5005
                );
            }
        }
    }

    // --- Also include VBAN virtual sinks as selectable cards ---
    // Only the send direction produces a sink; a receive-only instance is an
    // Audio/Source and belongs to the Input Mixing page instead.
    $vbanFile = $settings['mediaDirectory'] . "/config/pipewire-vban-instances.json";
    if (file_exists($vbanFile)) {
        $vbanData = json_decode(file_get_contents($vbanFile), true);
        if ($vbanData && isset($vbanData['instances']) && is_array($vbanData['instances'])) {
            foreach ($vbanData['instances'] as $inst) {
                if (!isset($inst['enabled']) || !$inst['enabled'])
                    continue;
                $mode = isset($inst['mode']) ? $inst['mode'] : 'receive';
                if ($mode !== 'send' && $mode !== 'both')
                    continue;

                $sinkNodeName = VBANNodeName($inst['name'], 'send');
                $instChannels = isset($inst['channels']) ? intval($inst['channels']) : 2;

                $pwNodeName = '';
                $sinkSearch = array();
                exec($SUDO . " " . $pwEnv . " pactl list sinks short 2>/dev/null | grep " . escapeshellarg($sinkNodeName), $sinkSearch);
                if (!empty($sinkSearch)) {
                    $sp = preg_split('/\s+/', trim($sinkSearch[0]));
                    if (count($sp) >= 2)
                        $pwNodeName = $sp[1];
                }

                $cards[] = array(
                    "cardNum" => -1,
                    "cardId" => 'vban_' . $inst['id'],
                    "cardName" => $inst['name'] . ' (VBAN Send)',
                    "device" => 0,
                    "deviceName" => "VBAN Sink",
                    "channels" => $instChannels,
                    "mixerControls" => array(),
                    "alsaPath" => "",
                    "byPath" => "",
                    "byId" => "",
                    "pwNodeName" => !empty($pwNodeName) ? $pwNodeName : $sinkNodeName,
                    "isVBAN" => true,
                    "vbanInstanceId" => $inst['id'],
                    "destIP" => isset($inst['destIP']) ? $inst['destIP'] : '',
                    "port" => isset($inst['port']) ? $inst['port'] : 6980
                );
            }
        }
    }

    return json($cards);
}

/////////////////////////////////////////////////////////////////////////////
// Helper: find the USB Transaction Translator (TT) that a full/low-speed
// device's isochronous traffic is scheduled through.
//
// Full-speed (12M) USB audio devices behind a high-speed hub share that
// hub's TT. A single-TT hub (bDeviceProtocol 01 — e.g. the VL805's internal
// hub that all four USB-A ports on a Pi 4 hang off) has one ~12Mbps
// periodic budget for ALL downstream full-speed devices, so two sound
// cards behind it fail with kernel "Not enough bandwidth for altsetting"
// errors (issue #2673). A multi-TT hub (bDeviceProtocol 02 — most decent
// powered hubs) has one TT per port, so each card gets its own budget.
//
// Returns null when the device is attached directly to an xHCI root port
// (no TT involved — the controller schedules full-speed natively), else:
//   array('hubPath', 'hubProduct', 'multiTT', 'port', 'ttKey')
// Devices sharing the same non-empty ttKey compete for one 12Mbps budget.
function UsbFindTTOwner($devPath, $sysfs = '/sys/bus/usb/devices')
{
    $path = $devPath;
    // Walk up the topology: "3-2.4.2" -> hub "3-2.4" (port 2) -> hub "3-2" ...
    // A path without '.' ("3-1") is attached directly to a root port.
    while (($dotPos = strrpos($path, '.')) !== false) {
        $port = substr($path, $dotPos + 1);
        $parent = substr($path, 0, $dotPos);
        $pSpeed = trim(@file_get_contents("$sysfs/$parent/speed"));
        if ($pSpeed === '480') {
            // Nearest high-speed hub upstream — this hub's TT carries the
            // device's full-speed traffic.
            $proto = trim(@file_get_contents("$sysfs/$parent/bDeviceProtocol"));
            $multiTT = ($proto === '2' || $proto === '02');
            return array(
                'hubPath' => $parent,
                'hubProduct' => trim(@file_get_contents("$sysfs/$parent/product")),
                'multiTT' => $multiTT,
                'port' => $port,
                // Multi-TT: one TT per port, so key on hub+port.
                // Single-TT: every downstream device shares one TT.
                'ttKey' => $multiTT ? ($parent . ':' . $port) : $parent,
            );
        }
        // Full-speed hub in between — the TT is further upstream.
        $path = $parent;
    }
    return null;
}

/////////////////////////////////////////////////////////////////////////////
// GET /api/pipewire/audio/usb-check
// Detect USB sound cards that share a single Transaction Translator and
// therefore cannot all stream audio at once (Pi 4 onboard ports, issue
// #2673). Also surfaces any "Not enough bandwidth" kernel log entries so
// the UI can report the failure even if the topology heuristic misses it.
function GetUsbAudioBandwidthCheck()
{
    global $SUDO;

    $sysfs = '/sys/bus/usb/devices';

    // Map USB "busnum:devnum" -> sysfs topology path (e.g. "3-2.4.2")
    $usbByBusDev = array();
    foreach (glob($sysfs . '/*') as $entry) {
        $name = basename($entry);
        // Skip interface entries ("3-2.4:1.0") and root hubs ("usb3")
        if (strpos($name, ':') !== false || !preg_match('/^\d+-[\d.]+$/', $name))
            continue;
        $busnum = trim(@file_get_contents("$entry/busnum"));
        $devnum = trim(@file_get_contents("$entry/devnum"));
        if ($busnum !== '' && $devnum !== '')
            $usbByBusDev[intval($busnum) . ':' . intval($devnum)] = $name;
    }

    // Enumerate USB-attached ALSA cards via /proc/asound/card*/usbbus
    $devices = array();
    $byTTKey = array();
    foreach (glob('/proc/asound/card*/usbbus') as $usbbusFile) {
        if (!preg_match('#/card(\d+)/#', $usbbusFile, $cm))
            continue;
        $cardNum = intval($cm[1]);
        $busDev = trim(@file_get_contents($usbbusFile)); // "003/006"
        if (!preg_match('#^(\d+)/(\d+)$#', $busDev, $bm))
            continue;
        $key = intval($bm[1]) . ':' . intval($bm[2]);
        if (!isset($usbByBusDev[$key]))
            continue;
        $usbPath = $usbByBusDev[$key];
        $speed = trim(@file_get_contents("$sysfs/$usbPath/speed"));

        $device = array(
            'cardNum' => $cardNum,
            'cardId' => trim(@file_get_contents("/proc/asound/card$cardNum/id")),
            'product' => trim(@file_get_contents("$sysfs/$usbPath/product")),
            'usbPath' => $usbPath,
            'speed' => $speed,
            'ttKey' => '',
            'hubProduct' => '',
            'singleTT' => false,
        );

        // Only full/low-speed devices consume shared TT bandwidth;
        // high-speed (480M+) audio devices are not affected.
        if ($speed === '12' || $speed === '1.5') {
            $tt = UsbFindTTOwner($usbPath);
            if ($tt !== null) {
                $device['ttKey'] = $tt['ttKey'];
                $device['hubProduct'] = $tt['hubProduct'];
                $device['singleTT'] = !$tt['multiTT'];
                $byTTKey[$tt['ttKey']][] = count($devices);
            }
        }
        $devices[] = $device;
    }

    // Any TT domain carrying 2+ full-speed sound cards is oversubscribed
    $conflicts = array();
    foreach ($byTTKey as $ttKey => $indexes) {
        if (count($indexes) < 2)
            continue;
        $cards = array();
        foreach ($indexes as $i) {
            $cards[] = array(
                'cardNum' => $devices[$i]['cardNum'],
                'cardId' => $devices[$i]['cardId'],
                'product' => $devices[$i]['product'],
                'usbPath' => $devices[$i]['usbPath'],
            );
        }
        $conflicts[] = array(
            'ttKey' => $ttKey,
            'hubProduct' => $devices[$indexes[0]]['hubProduct'],
            'cards' => $cards,
        );
    }

    // Kernel log evidence of the failure (needs root — dmesg is restricted)
    $kernelErrors = array();
    exec($SUDO . " dmesg 2>/dev/null | grep -iE 'not enough bandwidth|usb_set_interface failed' | tail -n 6", $kernelErrors);

    $model = trim(str_replace("\0", '', @file_get_contents('/proc/device-tree/model')));

    return json(array(
        'status' => (!empty($conflicts) || !empty($kernelErrors)) ? 'warning' : 'ok',
        'model' => $model,
        'devices' => $devices,
        'conflicts' => $conflicts,
        'kernelErrors' => $kernelErrors,
    ));
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/audio/group/volume
// Set volume (and optionally mute) for a specific group or member sink.
// Body: { "sink": "<nodeName>", "volume": 0-150 } or
//       { "sink": "<nodeName>", "volume": 0-150, "mute": true|false }
// Also persists the change into pipewire-audio-groups.json (matching the
// group/member whose node name resolves to "sink") so it survives an fppd
// restart or reboot via RestorePipeWireGroupVolumes() / restorePipeWireVolumes()
// -- mirrors the persistence SetInputGroupMemberVolume() already does.
function SetPipeWireGroupVolume($body = null)
{
    global $SUDO, $settings;

    $data = pw_volume_body($body);
    if (!isset($data['sink']) || !isset($data['volume'])) {
        http_response_code(400);
        return json(array("status" => "ERROR", "message" => "Missing sink or volume"));
    }

    $sinkName = $data['sink'];
    $sink = escapeshellarg($sinkName);
    $volume = intval($data['volume']);
    if ($volume < 0)
        $volume = 0;
    if ($volume > 150)
        $volume = 150;
    $isMuteToggle = isset($data['mute']);
    $mute = $isMuteToggle ? (bool) $data['mute'] : false;

    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp PULSE_RUNTIME_PATH=/run/pipewire-fpp/pulse";

    if ($isMuteToggle) {
        exec($SUDO . " " . $env . " timeout 5 pactl set-sink-mute $sink " . ($mute ? "1" : "0") . " 2>&1", $output, $return_val);
    } else {
        exec($SUDO . " " . $env . " timeout 5 pactl set-sink-volume $sink {$volume}% 2>&1", $output, $return_val);
    }

    if ($return_val) {
        return json(array("status" => "ERROR", "message" => "Failed to set volume", "output" => implode("\n", $output)));
    }

    // Persist into the saved config, resolving the sink node name back to the
    // group or member it belongs to using the same naming scheme applied
    // everywhere else in this file (fpp_group_<slug(name)> for a group,
    // fpp_fx_g<id>_<slug(cardId)> for a member's filter-chain, or the raw
    // WirePlumber node a member targets directly).
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-audio-groups.json";
    if (file_exists($configFile)) {
        $saved = pw_update_json_file($configFile, function (&$groupsData) use ($sinkName, $isMuteToggle, $mute, $volume) {
            if (!is_array($groupsData) || !isset($groupsData['groups'])) {
                return false;
            }
            $dirty = false;
            foreach ($groupsData['groups'] as &$group) {
                $groupName = isset($group['name']) ? $group['name'] : 'Group';
                $groupNodeName = 'fpp_group_' . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($groupName));
                if ($groupNodeName === $sinkName) {
                    if ($isMuteToggle) {
                        $group['mute'] = $mute;
                    } else {
                        $group['volume'] = $volume;
                        $group['mute'] = false;
                    }
                    $dirty = true;
                    break;
                }
                if (!isset($group['members']))
                    continue;
                $groupId = isset($group['id']) ? intval($group['id']) : 0;
                foreach ($group['members'] as &$member) {
                    $cardId = isset($member['cardId']) ? $member['cardId'] : '';
                    $fxNodeName = 'fpp_fx_g' . $groupId . '_' . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($cardId));
                    $nodeTarget = isset($member['nodeTarget']) ? $member['nodeTarget'] : '';
                    if ($fxNodeName === $sinkName || ($nodeTarget !== '' && $nodeTarget === $sinkName)) {
                        if ($isMuteToggle) {
                            $member['mute'] = $mute;
                        } else {
                            $member['volume'] = $volume;
                            $member['mute'] = false;
                        }
                        $dirty = true;
                        break 2;
                    }
                }
                unset($member);
            }
            unset($group);
            return $dirty;
        }, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES);
        if (!$saved)
            return pw_not_saved_warning($configFile, array(), true);
    }

    return json(array("status" => "OK"));
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/audio/eq/update
// Real-time EQ parameter update via pw-cli set-param
// Adjusts running filter-chain biquad controls without restarting PipeWire
function UpdatePipeWireEQRealtime()
{
    global $SUDO;

    $data = json_decode(file_get_contents('php://input'), true);
    $groupId = isset($data['groupId']) ? intval($data['groupId']) : 0;
    $cardId = isset($data['cardId']) ? $data['cardId'] : '';
    $bands = isset($data['bands']) ? $data['bands'] : array();
    $channels = isset($data['channels']) ? intval($data['channels']) : 2;

    if (empty($cardId) || empty($bands)) {
        http_response_code(400);
        return json(array("status" => "ERROR", "message" => "Missing cardId or bands"));
    }

    $nodeId = FindFXFilterChainNodeId($groupId, $cardId);

    if ($nodeId === null) {
        // Filter-chain not running — needs Apply first
        return json(array("status" => "NOT_RUNNING", "message" => "EQ filter not active — Save & Apply first"));
    }

    // Build named control key-value pairs for pw-cli set-param.
    // Filter-chain exposes params as: "eq_<ch>_<band>:Freq", "eq_<ch>_<band>:Q", "eq_<ch>_<band>:Gain"
    $channelLabels = array("l", "r", "c", "lfe", "rl", "rr", "sl", "sr");
    $numCh = min($channels, count($channelLabels));

    $paramPairs = array();
    for ($ch = 0; $ch < $numCh; $ch++) {
        $chLabel = $channelLabels[$ch];
        foreach ($bands as $bi => $band) {
            $prefix = "eq_{$chLabel}_{$bi}";
            $freq = floatval(isset($band['freq']) ? $band['freq'] : 1000);
            $q = floatval(isset($band['q']) ? $band['q'] : 1.0);
            $gain = floatval(isset($band['gain']) ? $band['gain'] : 0);
            $paramPairs[] = "\"$prefix:Freq\" $freq";
            $paramPairs[] = "\"$prefix:Q\" $q";
            $paramPairs[] = "\"$prefix:Gain\" $gain";
        }
    }

    $paramStr = implode(' ', $paramPairs);
    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp";
    $cmd = $SUDO . " " . $env . " pw-cli set-param " . intval($nodeId) . " Props '{ params = [ $paramStr ] }' 2>&1";
    exec($cmd, $output, $ret);

    if ($ret) {
        return json(array("status" => "ERROR", "message" => "pw-cli set-param failed", "output" => implode("\n", $output)));
    }

    return json(array("status" => "OK"));
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/audio/delay/update
// Real-time delay adjustment via pw-cli set-param
// Adjusts running filter-chain delay controls without restarting PipeWire
function UpdatePipeWireDelayRealtime()
{
    global $SUDO;

    $data = json_decode(file_get_contents('php://input'), true);
    $groupId = isset($data['groupId']) ? intval($data['groupId']) : 0;
    $cardId = isset($data['cardId']) ? $data['cardId'] : '';
    $delayMs = isset($data['delayMs']) ? floatval($data['delayMs']) : 0;
    $channels = isset($data['channels']) ? intval($data['channels']) : 2;

    if (empty($cardId)) {
        http_response_code(400);
        return json(array("status" => "ERROR", "message" => "Missing cardId"));
    }

    $nodeId = FindFXFilterChainNodeId($groupId, $cardId);

    if ($nodeId === null) {
        return json(array("status" => "NOT_RUNNING", "message" => "Filter chain not active — Save & Apply first"));
    }

    $delaySec = max(0, $delayMs / 1000.0);
    $channelLabels = array("l", "r", "c", "lfe", "rl", "rr", "sl", "sr");
    $numCh = min($channels, count($channelLabels));

    $paramPairs = array();
    for ($ch = 0; $ch < $numCh; $ch++) {
        $chLabel = $channelLabels[$ch];
        $paramPairs[] = "\"delay_{$chLabel}:Delay (s)\" $delaySec";
    }

    $paramStr = implode(' ', $paramPairs);
    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp";
    $cmd = $SUDO . " " . $env . " pw-cli set-param " . intval($nodeId) . " Props '{ params = [ $paramStr ] }' 2>&1";
    exec($cmd, $output, $ret);

    if ($ret) {
        return json(array("status" => "ERROR", "message" => "pw-cli set-param failed", "output" => implode("\n", $output)));
    }

    return json(array("status" => "OK"));
}

/////////////////////////////////////////////////////////////////////////////
// Helper: resolve the PipeWire combine-sink node name for an audio group
// by index (as ordered in pipewire-audio-groups.json).
function GetSyncCalibrationSinkForGroup($groupIndex)
{
    global $settings;

    $configFile = $settings['mediaDirectory'] . "/config/pipewire-audio-groups.json";
    if (!file_exists($configFile)) {
        return null;
    }
    $data = json_decode(file_get_contents($configFile), true);
    if (!is_array($data) || !isset($data['groups']) || !is_array($data['groups'])) {
        return null;
    }
    if (!isset($data['groups'][$groupIndex])) {
        return null;
    }
    $group = $data['groups'][$groupIndex];
    if (!isset($group['name']) || trim($group['name']) === '') {
        return null;
    }
    // Mirror the JS EscapeNodeName(): lowercase, non [a-z0-9_] -> _
    $norm = preg_replace('/[^a-z0-9_]/', '_', strtolower($group['name']));
    return "fpp_group_" . $norm;
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/audio/sync/start
// Start sync calibration mode: generate a click track and play it on loop
// directly to the selected group's combine sink (bypassing fppd routing).
function StartSyncCalibration()
{
    global $settings;

    $data = json_decode(file_get_contents('php://input'), true);
    $groupIndex = isset($data['groupIndex']) ? intval($data['groupIndex']) : 0;
    $mediaFile = isset($data['mediaFile']) ? trim($data['mediaFile']) : '';

    $sinkName = GetSyncCalibrationSinkForGroup($groupIndex);
    if (!$sinkName) {
        return json(array("status" => "ERROR", "message" => "Could not resolve target sink for group index " . $groupIndex . " — make sure the group has been saved/applied."));
    }

    // Stop any existing calibration playback first
    StopSyncCalibrationInternal();

    // If the user picked a media file, play that to the group sink; otherwise
    // generate (if needed) and loop the click track.
    if ($mediaFile !== '') {
        // Resolve the file under the music directory; reject anything escaping it.
        $musicDir = $settings['mediaDirectory'] . "/music";
        $resolved = realpath($musicDir . "/" . $mediaFile);
        if ($resolved === false || !PathIsWithin($resolved, realpath($musicDir)) || !is_file($resolved)) {
            return json(array("status" => "ERROR", "message" => "Media file not found: " . $mediaFile));
        }
        return StartSyncCalibrationPlayback($sinkName, $resolved, false);
    }

    $clickFile = $settings['mediaDirectory'] . "/music/fpp_sync_click.wav";
    if (!file_exists($clickFile)) {
        // Synthesize the click track in pure PHP (no ffmpeg/sox) — see
        // GenerateSyncClickTrack, which reproduces the original alternating
        // high/low click waveform bit-for-bit.
        if (!GenerateSyncClickTrack($clickFile)) {
            return json(array("status" => "ERROR", "message" => "Failed to generate click track"));
        }
    }

    return StartSyncCalibrationPlayback($sinkName, $clickFile, true);
}

// Synthesize the sync calibration click track as a 16-bit mono 44100 Hz WAV.
// Pattern, per 2-second block repeated 30x => 60s:
//   [20ms @ 1000Hz][980ms silence][20ms @ 600Hz][980ms silence]
// This is identical to the track the old ffmpeg pipeline produced
// (sine 0.02s + apad 0.98s, concat high/low, looped to 60s) but needs no
// external tools.
function GenerateSyncClickTrack($path)
{
    $rate = 44100;
    $clickSamples = (int) round(0.02 * $rate);          // 882 samples (20 ms)
    $silenceSamples = $rate - $clickSamples;            // remainder of the 1s window
    $amplitude = 32767;

    // Build the two 20 ms click bursts, sample by sample.
    $click1000 = '';
    $click600 = '';
    for ($i = 0; $i < $clickSamples; $i++) {
        $t = $i / $rate;
        $v1 = (int) round($amplitude * sin(2 * M_PI * 1000 * $t));
        $v6 = (int) round($amplitude * sin(2 * M_PI * 600 * $t));
        // signed 16-bit little-endian
        $click1000 .= pack('v', $v1 & 0xFFFF);
        $click600 .= pack('v', $v6 & 0xFFFF);
    }
    $silence = str_repeat("\x00\x00", $silenceSamples);

    // One 2-second block (high click + silence + low click + silence), x30.
    $block = $click1000 . $silence . $click600 . $silence;
    $pcm = str_repeat($block, 30);

    $dataLen = strlen($pcm);
    $byteRate = $rate * 2;   // mono, 16-bit => 2 bytes/sample
    $header = 'RIFF' . pack('V', 36 + $dataLen) . 'WAVE'
        . 'fmt ' . pack('V', 16) . pack('v', 1) . pack('v', 1)
        . pack('V', $rate) . pack('V', $byteRate) . pack('v', 2) . pack('v', 16)
        . 'data' . pack('V', $dataLen);

    return @file_put_contents($path, $header . $pcm) !== false;
}

// Spawn a GStreamer pipeline (decodebin -> pipewiresink) targeted at the
// group sink.  $loop: if true, restart playback indefinitely until stopped.
function StartSyncCalibrationPlayback($sinkName, $absFile, $loop)
{
    global $SUDO;

    $pidFile = "/tmp/fpp_sync_cal.pid";
    $logFile = "/tmp/fpp_sync_cal.log";

    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp";
    $sinkArg = escapeshellarg($sinkName);
    $fileArg = escapeshellarg($absFile);

    // Decode any container/codec with GStreamer and route straight to the
    // group's combine sink via pipewiresink (matches fppd's media engine; no
    // ffmpeg/pw-cat).
    $playOnce = "$env gst-launch-1.0 -q filesrc location=$fileArg ! decodebin ! audioconvert ! audioresample"
        . " ! pipewiresink target-object=$sinkArg 2>>" . escapeshellarg($logFile);

    $runFile = null;
    if ($loop) {
        // Repeat indefinitely via a shell loop gated on a per-session guard
        // file.  The guard MUST be created before launch — otherwise the loop's
        // first `[ -f ... ]` test can win the race against the write below and
        // the loop exits before ever playing (this happens reliably under the
        // sudo'd web context, which is why the click track "wouldn't restart").
        // It is also uniquely named per session so a stale loop can never be
        // revived by a later start re-creating a shared file.
        $token = bin2hex(random_bytes(6));
        $runFile = "/tmp/fpp_sync_cal.{$token}.run";
        @file_put_contents($runFile, "1");
        $inner = "while [ -f " . escapeshellarg($runFile) . " ]; do $playOnce; sleep 0.1; done";
    } else {
        $inner = $playOnce;
    }

    // Launch via setsid in background; record the supervisor PID so Stop can kill the whole group.
    $shell = "setsid sh -c " . escapeshellarg($inner) . " >/dev/null 2>>" . escapeshellarg($logFile) . " & echo \$!";
    $cmd = $SUDO . " $env sh -c " . escapeshellarg($shell);

    $pid = trim(shell_exec($cmd));
    if (!ctype_digit($pid)) {
        if ($runFile !== null) {
            @unlink($runFile);
        }
        return json(array("status" => "ERROR", "message" => "Failed to start playback to sink '$sinkName'"));
    }
    @file_put_contents($pidFile, $pid);

    return json(array(
        "status" => "OK",
        "message" => "Sync calibration started on sink $sinkName",
        "sink" => $sinkName,
        "pid" => intval($pid),
    ));
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/audio/sync/stop
// Stop sync calibration playback
function StopSyncCalibration()
{
    StopSyncCalibrationInternal();
    return json(array("status" => "OK", "message" => "Sync calibration stopped"));
}

function StopSyncCalibrationInternal()
{
    global $SUDO;

    $pidFile = "/tmp/fpp_sync_cal.pid";

    // Invalidate every loop guard first so any running loop exits after its
    // current iteration even if the PID-group kill below misses it.
    foreach (glob("/tmp/fpp_sync_cal.*.run") as $runFile) {
        @unlink($runFile);
    }

    $pid = null;
    if (file_exists($pidFile)) {
        $pid = intval(trim(@file_get_contents($pidFile)));
        @unlink($pidFile);
    }

    if ($pid > 0) {
        // Kill the entire process group (setsid'd) — supervisor + gst-launch.
        @exec($SUDO . " kill -TERM -" . $pid . " 2>/dev/null");
        usleep(150000);
        @exec($SUDO . " kill -KILL -" . $pid . " 2>/dev/null");
    }

    // Belt-and-suspenders: nuke any straggler gst-launch playback fed by us.
    @exec($SUDO . " pkill -f 'gst-launch-1.0.*target-object=fpp_' 2>/dev/null");

    // Also stop any legacy fppd-driven click track in case an older session
    // started one before this fix shipped.
    $url = LocalWebURL('/api/command/Stop%20Media');
    $ctx = stream_context_create(array('http' => array('method' => 'POST', 'timeout' => 5,
        'header' => "Content-Type: application/json\r\n", 'content' => '["fpp_sync_click.wav"]')));
    @file_get_contents($url, false, $ctx);
}

/////////////////////////////////////////////////////////////////////////////
// Helper: Find the PipeWire node ID for a member's filter-chain
// Looks for "fpp_fx_g<groupId>_<cardId>" first, falls back to legacy "fpp_eq_g<groupId>_<cardId>"
function FindFXFilterChainNodeId($groupId, $cardId)
{
    global $SUDO;

    $cardIdNorm = preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($cardId));
    $fxNodeName = "fpp_fx_g" . intval($groupId) . "_" . $cardIdNorm;
    // Legacy name for backward compatibility
    $eqNodeName = "fpp_eq_g" . intval($groupId) . "_" . $cardIdNorm;

    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp";
    $pwOutput = array();
    exec($SUDO . " " . $env . " pw-cli list-objects Node 2>/dev/null", $pwOutput);

    $nodeId = null;
    $currentId = null;
    foreach ($pwOutput as $line) {
        if (preg_match('/^\s+id (\d+),/', $line, $m)) {
            $currentId = $m[1];
        }
        if (preg_match('/node\.name\s*=\s*"(.+?)"/', $line, $m)) {
            if ($m[1] === $fxNodeName || $m[1] === $eqNodeName) {
                $nodeId = $currentId;
                break;
            }
        }
    }

    return $nodeId;
}

/////////////////////////////////////////////////////////////////////////////
// Helper: Install WirePlumber Lua hook that prevents default-target fallback
// for FPP combine-stream and filter-chain output nodes.
// Without this hook, WirePlumber may create rogue links from combine outputs
// to the default ALSA sink (e.g. Sound Blaster), causing doubled audio, and
// may link filter-chain outputs back to the combine sink, creating loops.
function InstallWirePlumberFppLinkingHook($SUDO)
{
    // The hook is shipped as static files in the repo (/opt/fpp/etc) and copied
    // into place at image build; this just (re)deploys them into WirePlumber's
    // search paths. Kept in sync with FPPINIT's C++ boot path
    // (ensureWirePlumberLinkingHook), which installs the same files at boot.
    $luaSrc = "/opt/fpp/etc/wireplumber/scripts/linking/fpp-block-combine-fallback.lua";
    $luaPath = "/usr/share/wireplumber/scripts/linking/fpp-block-combine-fallback.lua";
    if (file_exists($luaSrc)) {
        exec($SUDO . " /bin/mkdir -p /usr/share/wireplumber/scripts/linking");
        exec($SUDO . " cp " . escapeshellarg($luaSrc) . " " . escapeshellarg($luaPath));
        exec($SUDO . " chmod 644 " . escapeshellarg($luaPath));
    }

    $confSrc = "/opt/fpp/etc/wireplumber/wireplumber.conf.d/60-fpp-block-combine-fallback.conf";
    $wpConfPath = "/etc/wireplumber/wireplumber.conf.d/60-fpp-block-combine-fallback.conf";
    if (file_exists($confSrc)) {
        exec($SUDO . " /bin/mkdir -p /etc/wireplumber/wireplumber.conf.d");
        exec($SUDO . " cp " . escapeshellarg($confSrc) . " " . escapeshellarg($wpConfPath));
        exec($SUDO . " chmod 644 " . escapeshellarg($wpConfPath));
    }
}

/////////////////////////////////////////////////////////////////////////////
//  INPUT GROUPS (MIX BUSES)
/////////////////////////////////////////////////////////////////////////////

/////////////////////////////////////////////////////////////////////////////
// GET /api/pipewire/audio/input-groups
function GetPipeWireInputGroups()
{
    global $settings;
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-input-groups.json";

    if (file_exists($configFile)) {
        $data = json_decode(file_get_contents($configFile), true);
        if ($data === null) {
            $data = array("inputGroups" => array());
        }
    } else {
        $data = array("inputGroups" => array());
    }

    return json($data);
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/audio/input-groups
function SavePipeWireInputGroups()
{
    global $settings;
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-input-groups.json";

    $data = file_get_contents('php://input');
    $decoded = json_decode($data, true);

    if ($decoded === null) {
        http_response_code(400);
        return json(array("status" => "ERROR", "message" => "Invalid JSON"));
    }

    // Validate structure
    if (!isset($decoded['inputGroups']) || !is_array($decoded['inputGroups'])) {
        http_response_code(400);
        return json(array("status" => "ERROR", "message" => "Missing 'inputGroups' array"));
    }
    // Store names the way the generators will write them (PwConfSanitize()),
    // so node names derived from the saved names match the generated config.
    $decoded = PwConfSanitize($decoded);

    $refused = pw_same_name_response($decoded['inputGroups']);
    if ($refused !== null)
        return $refused;

    // Assign IDs if missing
    $maxId = 0;
    foreach ($decoded['inputGroups'] as &$group) {
        if (isset($group['id']) && $group['id'] > $maxId) {
            $maxId = $group['id'];
        }
    }
    unset($group);
    foreach ($decoded['inputGroups'] as &$group) {
        if (!isset($group['id']) || $group['id'] <= 0) {
            $maxId++;
            $group['id'] = $maxId;
        }
    }
    unset($group);

    $saved = pw_update_json_file($configFile, function (&$cur) use ($decoded) {
        $cur = $decoded;
        return true;
    }, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES);
    if (!$saved)
        return pw_not_saved_response($configFile);

    // Trigger a JSON Configuration Backup
    GenerateBackupViaAPI('PipeWire input groups were modified.');

    return json(array("status" => "OK", "data" => $decoded));
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/audio/input-groups/apply
// Generates PipeWire input group config and restarts PipeWire services
function ApplyPipeWireInputGroups($skipRestart = false)
{
    global $settings, $SUDO;

    // No graph to apply to: it would write config files, stop playback and
    // restart fppd for nothing.
    if (PlatformHasNoPipeWire()) {
        return PipeWireNotSupportedHere();
    }

    $configFile = $settings['mediaDirectory'] . "/config/pipewire-input-groups.json";
    $confPath = "/etc/pipewire/pipewire.conf.d/96-fpp-input-groups.conf";
    $cachedConf = $settings['mediaDirectory'] . "/config/pipewire-input-groups.conf";

    if (!file_exists($configFile)) {
        // No input groups — clean up and reapply output groups only
        if (file_exists($confPath)) {
            exec($SUDO . " rm -f " . escapeshellarg($confPath));
        }
        if (file_exists($cachedConf)) {
            unlink($cachedConf);
        }
        // Restart PipeWire
        // Stop playback first so fppd releases its client cleanly, and let
        // RestartPipeWireStack() bring fppd back -- it was left holding a dead
        // PipeWire connection here, so clearing input groups silently killed
        // audio until something else restarted it.
        if (!$skipRestart) {
            $playbackState = StopFppdPlaybackSafe();
            RestartPipeWireStack();
            ResumeFppdPlayback($playbackState);
        }
        return json(array("status" => "OK", "message" => "Input groups cleared, PipeWire restarted"));
    }

    $raw = file_get_contents($configFile);
    if ($raw === false) {
        http_response_code(500);
        return json(array("status" => "ERROR", "message" => "pipewire-input-groups.json could not be read; the current PipeWire configuration was left in place."));
    }
    $data = json_decode($raw, true);
    // As for output groups: a file that won't parse or be read must not clear the conf.
    if ($data === null && json_last_error() !== JSON_ERROR_NONE && trim((string) $raw) !== '') {
        error_log("ApplyPipeWireInputGroups: $configFile is not valid JSON; PipeWire config left as it was");
        http_response_code(500);
        return json(array("status" => "ERROR", "message" => "pipewire-input-groups.json is not valid JSON; the current PipeWire configuration was left in place. Re-save the input groups to fix it."));
    }
    if ($data === null || !isset($data['inputGroups']) || empty($data['inputGroups'])) {
        // Remove any existing config
        if (file_exists($confPath)) {
            exec($SUDO . " rm -f " . escapeshellarg($confPath));
        }
        if (file_exists($cachedConf)) {
            unlink($cachedConf);
        }
        // Stop playback first so fppd releases its client cleanly, and let
        // RestartPipeWireStack() bring fppd back -- it was left holding a dead
        // PipeWire connection here, so clearing input groups silently killed
        // audio until something else restarted it.
        if (!$skipRestart) {
            $playbackState = StopFppdPlaybackSafe();
            RestartPipeWireStack();
            ResumeFppdPlayback($playbackState);
        }
        return json(array("status" => "OK", "message" => "Input groups cleared, PipeWire restarted"));
    }

    // Load output groups config to determine routing
    $outputGroupsFile = $settings['mediaDirectory'] . "/config/pipewire-audio-groups.json";
    $outputGroups = array();
    if (file_exists($outputGroupsFile)) {
        $ogData = json_decode(file_get_contents($outputGroupsFile), true);
        if (is_array($ogData) && isset($ogData['groups'])) {
            $outputGroups = $ogData['groups'];
        }
    }

    // Generate PipeWire config
    $conf = GeneratePipeWireInputGroupsConfig($data['inputGroups'], $outputGroups);

    // Ensure directory exists
    exec($SUDO . " /bin/mkdir -p /etc/pipewire/pipewire.conf.d");

    // Write via temp file + sudo cp
    $tmpFile = tempnam(sys_get_temp_dir(), 'fpp_pw_ig_');
    file_put_contents($tmpFile, $conf);
    exec($SUDO . " cp " . escapeshellarg($tmpFile) . " " . escapeshellarg($confPath));
    exec($SUDO . " chmod 644 " . escapeshellarg($confPath));
    unlink($tmpFile);

    // Cache a copy
    file_put_contents($cachedConf, $conf);

    // Update WirePlumber hook to include input group patterns
    InstallWirePlumberFppLinkingHook($SUDO);

    // Stop fppd playback before restarting PipeWire (with timeout protection).
    // With no restart the show is left alone: stopped here, a scheduled one
    // would stay stopped.
    $playbackState = $skipRestart ? array('wasPlaying' => false) : StopFppdPlaybackSafe(3);
    $wasPlaying = $playbackState['wasPlaying'];

    // Build slot targets and write settings to file BEFORE PipeWire restart.
    // fppd reads PipeWireSinkName from settings file when creating new
    // pipelines, so this ensures the correct target even if fppd's command
    // socket is temporarily unresponsive.
    $slotTargets = array();
    $slotGroupCount = array();
    $slotSourceIds = array();
    foreach ($data['inputGroups'] as $ig) {
        if (!isset($ig['enabled']) || !$ig['enabled'])
            continue;
        if (!isset($ig['members']) || empty($ig['members']))
            continue;
        $igNodeName = "fpp_input_" . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($ig['name']));
        foreach ($ig['members'] as $mbr) {
            if (isset($mbr['type']) && $mbr['type'] === 'fppd_stream') {
                $sourceId = isset($mbr['sourceId']) ? $mbr['sourceId'] : 'fppd_stream_1';
                $slotNum = 1;
                if (preg_match('/fppd_stream_(\d+)/', $sourceId, $m)) {
                    $slotNum = intval($m[1]);
                }
                // Track how many groups claim this slot
                if (!isset($slotGroupCount[$slotNum])) {
                    $slotGroupCount[$slotNum] = 0;
                }
                $slotGroupCount[$slotNum]++;
                // First input group wins for single-group case
                if (!isset($slotTargets[$slotNum])) {
                    $slotTargets[$slotNum] = $igNodeName;
                    $slotSourceIds[$slotNum] = $sourceId;
                }
            }
        }
    }
    // If a stream slot is claimed by multiple groups, redirect fppd to
    // the null-sink tee instead of the first input group directly.
    foreach ($slotGroupCount as $slotNum => $cnt) {
        if ($cnt > 1 && isset($slotSourceIds[$slotNum])) {
            $sourceId = $slotSourceIds[$slotNum];
            $slotTargets[$slotNum] = "fpp_tee_" . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($sourceId));
        }
    }

    // Write PipeWireSinkName to file BEFORE PipeWire restart
    $fppdTarget = isset($slotTargets[1]) ? $slotTargets[1] : '';
    if (!empty($fppdTarget)) {
        WriteSettingToFile('PipeWireSinkName', $fppdTarget);
    }
    for ($s = 2; $s <= 5; $s++) {
        $key = "PipeWireSinkName_$s";
        if (isset($slotTargets[$s])) {
            WriteSettingToFile($key, $slotTargets[$s]);
        } else {
            WriteSettingToFile($key, '');
        }
    }

    // Restart the stack, and fppd with it (skipped when $skipRestart=true — the
    // caller owns the sequence).  fppd was not being restarted here either, so
    // applying input groups left it on a dead PipeWire connection.  The restart
    // puts the saved levels back before anything plays through the rebuilt
    // sinks and streams.
    if (!$skipRestart) {
        RestartPipeWireStack();
    }

    // Set PipeWire default sink and push setting to fppd (best-effort)
    if (!empty($fppdTarget)) {
        $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp PULSE_RUNTIME_PATH=/run/pipewire-fpp/pulse";
        exec($SUDO . " " . $env . " pactl set-default-sink " . escapeshellarg($fppdTarget) . " 2>&1");
        SetFppdSetting('PipeWireSinkName', $fppdTarget);
    }
    for ($s = 2; $s <= 5; $s++) {
        $key = "PipeWireSinkName_$s";
        if (isset($slotTargets[$s])) {
            SetFppdSetting($key, $slotTargets[$s]);
        } else {
            SetFppdSetting($key, '');
        }
    }

    // Resume playback if it was active
    ResumeFppdPlayback($playbackState);

    return json(array(
        "status" => "OK",
        "message" => "Input groups applied, PipeWire restarted"
            . ($wasPlaying ? ", playback resumed" : ""),
        "fppdTarget" => $fppdTarget,
        "restartRequired" => true
    ));
}

/////////////////////////////////////////////////////////////////////////////
// The mix bus's own sink node, from the group's name.  Shared by every caller
// that has to address the bus rather than something feeding it.
// KEEP IN SYNC with the node.name GeneratePipeWireInputGroupsConfig() emits.
function InputGroupNodeName($groupName)
{
    return "fpp_input_" . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($groupName));
}

/////////////////////////////////////////////////////////////////////////////
// The combine-stream an input group's routing paths leave from: the bus
// itself, or with effects on, the route node after its filter chain.
// KEEP IN SYNC with GeneratePipeWireInputGroupsConfig().
function InputGroupRoutingNodeName($ig)
{
    $hasEffects = isset($ig['effects']['eq']['enabled']) && $ig['effects']['eq']['enabled']
        && isset($ig['effects']['eq']['bands']) && !empty($ig['effects']['eq']['bands']);
    return $hasEffects ? "fpp_route_ig_" . intval($ig['id']) : InputGroupNodeName(isset($ig['name']) ? $ig['name'] : '');
}

/////////////////////////////////////////////////////////////////////////////
// The loopback that carries an input group member's send level into the bus.
// An fppd stream that fans out to several buses has one per bus, named by its
// source; one that feeds a single bus has none (it connects straight to the
// bus), and the name then matches nothing in the graph.
//
// This is the one place the name is derived.  GeneratePipeWireInputGroupsConfig()
// emits it, and every lookup -- the volume and mute APIs, the level restore,
// the status view and the control facade -- calls this, so they cannot drift.
// It is built from the member's own saved fields only, never from the
// AES67/Opus RTP/VBAN instance a member points at: every caller has the member
// record, and renaming an instance must not rename the loopback its saved
// levels are set on.  The name is sanitized the way the generator sanitizes its
// whole input, so a quote or backslash in it slugs the same on both sides.
// KEEP IN SYNC with restoreInputGroupSendAndPathLevels() in
// src/boot/FPPINIT_Audio.cpp, which mirrors it in C++.
function InputGroupMemberLoopbackName($groupId, $mbr, $memberIndex)
{
    if ((isset($mbr['type']) ? $mbr['type'] : '') === 'fppd_stream') {
        $slug = isset($mbr['sourceId']) ? $mbr['sourceId'] : 'fppd_stream_1';
    } else {
        $slug = isset($mbr['name']) ? $mbr['name'] : "Member $memberIndex";
    }
    return "fpp_loopback_ig{$groupId}_" . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower(PwConfSanitize(strval($slug))));
}

/////////////////////////////////////////////////////////////////////////////
// The node(s) a loopback's level is set on, node id => channel count.
// PipeWire loopback modules create sub-nodes named input.NAME and output.NAME
// (there is no bare parent node); the level belongs on the playback side
// alone -- set on both, one member's trim would be applied twice.
function pw_find_loopback_level_nodes($objects, $loopbackNodeName)
{
    $nodeIds = array();
    $fallbackIds = array();
    foreach ($objects as $obj) {
        $type = isset($obj['type']) ? $obj['type'] : '';
        if ($type !== 'PipeWire:Interface:Node')
            continue;
        $props = isset($obj['info']['props']) ? $obj['info']['props'] : array();
        $nm = isset($props['node.name']) ? $props['node.name'] : '';
        if ($nm === 'output.' . $loopbackNodeName) {
            $nodeIds[$obj['id']] = pw_node_channel_count($obj);
        } elseif ($nm === $loopbackNodeName || $nm === 'input.' . $loopbackNodeName) {
            $fallbackIds[$obj['id']] = pw_node_channel_count($obj);
        }
    }
    return empty($nodeIds) ? $fallbackIds : $nodeIds;
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/audio/input-group/volume
// Set a mix bus's own output level (and optionally mute it).
// Body: { "groupId": 1, "volume": 0-100 } or { ..., "mute": true|false }
//
// This is the bus's fader, not a source's: the combine-stream sink every
// member mixes into, downstream of what feeds it and upstream of the routing
// paths that leave it.  The saved inputGroups[].volume had no control and
// nothing applying it, so a mix bus had no output level of its own at all --
// the only reachable levels were its sources' and its routes'.
//
// pactl, matching the output-group and master faders, so a percentage means
// the same thing on every fader the UI shows.
function SetInputGroupVolume($bodyOverride = null)
{
    global $SUDO, $settings;

    $body = pw_volume_body($bodyOverride);
    if (!$body || !isset($body['groupId']) || !isset($body['volume'])) {
        return json(array("status" => "error", "message" => "Missing groupId or volume"));
    }

    $groupId = intval($body['groupId']);
    $volumePct = max(0, min(100, intval($body['volume'])));
    $isMuteToggle = isset($body['mute']);
    $muted = $isMuteToggle ? (bool) $body['mute'] : false;

    $configFile = $settings['mediaDirectory'] . "/config/pipewire-input-groups.json";
    if (!file_exists($configFile)) {
        return json(array("status" => "error", "message" => "No input groups configured"));
    }
    $data = json_decode(file_get_contents($configFile), true);
    if (!is_array($data) || !isset($data['inputGroups'])) {
        return json(array("status" => "error", "message" => "Invalid input groups config"));
    }

    $nodeName = '';
    foreach ($data['inputGroups'] as $ig) {
        if (isset($ig['id']) && intval($ig['id']) === $groupId) {
            $nodeName = InputGroupNodeName(isset($ig['name']) ? $ig['name'] : 'Input Group');
            break;
        }
    }
    if ($nodeName === '') {
        return json(array("status" => "error", "message" => "Input group $groupId not found"));
    }

    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp PULSE_RUNTIME_PATH=/run/pipewire-fpp/pulse";
    if ($isMuteToggle) {
        exec($SUDO . " " . $env . " pactl set-sink-mute " . escapeshellarg($nodeName) . " " . ($muted ? "1" : "0") . " 2>&1", $out, $rv);
    } else {
        exec($SUDO . " " . $env . " pactl set-sink-volume " . escapeshellarg($nodeName) . " {$volumePct}% 2>&1", $out, $rv);
    }
    $success = ($rv === 0);

    $saved = pw_update_json_file($configFile, function (&$data) use ($groupId, $isMuteToggle, $muted, $volumePct) {
        if (!is_array($data) || !isset($data['inputGroups'])) {
            return false;
        }
        foreach ($data['inputGroups'] as &$ig) {
            if (isset($ig['id']) && intval($ig['id']) === $groupId) {
                if ($isMuteToggle) {
                    $ig['mute'] = $muted;
                } else {
                    $ig['volume'] = $volumePct;
                    $ig['mute'] = false;
                }
                break;
            }
        }
        unset($ig);
        return true;
    }, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES);

    $what = $isMuteToggle
        ? ($muted ? "Muted $nodeName" : "Unmuted $nodeName")
        : "Bus volume set to {$volumePct}% on $nodeName";

    $answer = array(
        "status" => $success ? "OK" : "error",
        "message" => $success ? $what : "Failed to set volume on $nodeName",
        "nodeName" => $nodeName,
        "volume" => $volumePct
    );
    if (!$saved)
        return pw_not_saved_warning($configFile, $answer, $success);
    return json($answer);
}

/////////////////////////////////////////////////////////////////////////////
// Reapply the saved mix bus levels, and the levels inside the input groups:
// each member's send into its bus and each routing path from a bus to an
// output group.  Every one of those nodes is rebuilt at full volume each time
// the PipeWire stack starts, so without this a fader lasts only until the next
// apply or reboot.  The generated config does carry the member and path levels
// (channelmix.volume), but PipeWire keeps that as a node property and does not
// apply it.
// KEEP IN SYNC with restorePipeWireInputGroupVolumes() in FPPINIT_Audio.cpp.
function RestorePipeWireInputGroupVolumes($inputGroups = null)
{
    global $SUDO, $settings;

    if ($inputGroups === null) {
        $configFile = $settings['mediaDirectory'] . "/config/pipewire-input-groups.json";
        if (!file_exists($configFile))
            return;
        $data = json_decode(file_get_contents($configFile), true);
        if (!is_array($data) || !isset($data['inputGroups']))
            return;
        $inputGroups = $data['inputGroups'];
    }

    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp PULSE_RUNTIME_PATH=/run/pipewire-fpp/pulse";

    foreach ($inputGroups as $ig) {
        if (!isset($ig['enabled']) || !$ig['enabled'])
            continue;
        $nodeName = escapeshellarg(InputGroupNodeName(isset($ig['name']) ? $ig['name'] : 'Input Group'));
        $vol = isset($ig['volume']) ? intval($ig['volume']) : 100;
        exec($SUDO . " " . $env . " pactl set-sink-volume $nodeName {$vol}% 2>/dev/null");
        exec($SUDO . " " . $env . " pactl set-sink-mute $nodeName " . (!empty($ig['mute']) ? "1" : "0") . " 2>/dev/null");
    }

    RestoreInputGroupSendAndPathLevels($inputGroups);
}

/////////////////////////////////////////////////////////////////////////////
// The member send and routing path levels RestorePipeWireInputGroupVolumes()
// puts back, set as the live faders set them (SetInputGroupMemberVolume(),
// SetRoutingPathVolume()).  Every level is set, 100% included: WirePlumber
// restores a stream's last live level when the stream comes back, which need
// not be the saved one.  A muted member or path has no node to set -- the
// generated config leaves it out of the graph.
function RestoreInputGroupSendAndPathLevels($inputGroups)
{
    global $SUDO, $settings;

    $outputNodes = array();
    $ogFile = $settings['mediaDirectory'] . "/config/pipewire-audio-groups.json";
    $ogData = file_exists($ogFile) ? json_decode(file_get_contents($ogFile), true) : null;
    if (is_array($ogData) && isset($ogData['groups']) && is_array($ogData['groups'])) {
        foreach ($ogData['groups'] as $og) {
            if (is_array($og) && isset($og['id'])) {
                $outputNodes[intval($og['id'])] = "fpp_group_" .
                    preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower(isset($og['name']) ? $og['name'] : 'Group'));
            }
        }
    }

    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp";
    $objects = json_decode((string) shell_exec($SUDO . " " . $env . " pw-dump 2>/dev/null"), true);
    if (!is_array($objects))
        return;

    foreach ($inputGroups as $ig) {
        if (!is_array($ig) || empty($ig['enabled']) || !isset($ig['id']))
            continue;
        $groupId = intval($ig['id']);

        $members = isset($ig['members']) && is_array($ig['members']) ? $ig['members'] : array();
        foreach ($members as $mi => $mbr) {
            if (!is_array($mbr) || !empty($mbr['mute']))
                continue;
            $level = isset($mbr['volume']) ? intval($mbr['volume']) : 100;
            foreach (pw_find_loopback_level_nodes($objects, InputGroupMemberLoopbackName($groupId, $mbr, $mi)) as $nid => $channels) {
                pw_set_node_volume_linear($nid, $level / 100.0, $channels);
            }
        }

        // Every path the bus has (its outputs), at its saved level or the
        // generator's default of 100% when the routing matrix has none.
        $outputs = isset($ig['outputs']) && is_array($ig['outputs']) ? $ig['outputs'] : array();
        $routing = isset($ig['routing']) && is_array($ig['routing']) ? $ig['routing'] : array();
        $routingNodeName = InputGroupRoutingNodeName($ig);
        foreach ($outputs as $ogId) {
            $path = isset($routing[strval($ogId)]) && is_array($routing[strval($ogId)]) ? $routing[strval($ogId)] : array();
            if (!empty($path['mute']) || !isset($outputNodes[intval($ogId)]))
                continue;
            $level = isset($path['volume']) ? intval($path['volume']) : 100;
            foreach (pw_find_combine_streams($objects, $routingNodeName, $outputNodes[intval($ogId)]) as $nid => $channels) {
                pw_set_node_volume_linear($nid, $level / 100.0, $channels);
            }
        }
    }
}

/////////////////////////////////////////////////////////////////////////////
// Helper: persist an input-group member's level so it survives a restart and
// so the next GET reports what the fader was just moved to.  A mute keeps the
// saved percentage -- that is what unmuting restores it to.
// Whether input group members $a and $b, at $memberIndex of group $groupId,
// are the same source, i.e. the same loopback node.  Members are addressed by
// position, and a Save made meanwhile can move another member into it.
function pw_same_input_member($groupId, $a, $b, $memberIndex)
{
    return (isset($a['type']) ? $a['type'] : '') === (isset($b['type']) ? $b['type'] : '')
        && InputGroupMemberLoopbackName($groupId, $a, $memberIndex) === InputGroupMemberLoopbackName($groupId, $b, $memberIndex);
}

// $expect, when given, is the member as the caller read it: the level is not
// saved onto a different member that has since taken its place.
function PersistInputGroupMemberVolume($configFile, $groupId, $memberIndex, $volumePct, $isMuteToggle, $muted, $expect = null)
{
    return pw_update_json_file($configFile, function (&$data) use ($groupId, $memberIndex, $volumePct, $isMuteToggle, $muted, $expect) {
        if (!is_array($data) || !isset($data['inputGroups'])) {
            return false;
        }
        foreach ($data['inputGroups'] as &$ig) {
            if (isset($ig['id']) && intval($ig['id']) === $groupId) {
                if (!isset($ig['members'][$memberIndex])) {
                    return false; // removed since the caller read it
                }
                if ($expect !== null && !pw_same_input_member($groupId, $ig['members'][$memberIndex], $expect, $memberIndex)) {
                    return false; // another member has taken its place
                }
                if ($isMuteToggle) {
                    $ig['members'][$memberIndex]['mute'] = $muted;
                } else {
                    $ig['members'][$memberIndex]['volume'] = $volumePct;
                    $ig['members'][$memberIndex]['mute'] = false;
                }
                break;
            }
        }
        unset($ig);
        return true;
    });
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/audio/input-groups/volume
// Real-time volume control for an input group member.
// Body: { "groupId": 1, "memberIndex": 0, "volume": 75 }
// Moves the running loopback node's level without a restart -- or, for a
// stream that feeds only this bus and so has no loopback, fppd's own stage.
function SetInputGroupMemberVolume($bodyOverride = null)
{
    global $SUDO, $settings;

    $body = pw_volume_body($bodyOverride);
    if (!$body || !isset($body['groupId']) || !isset($body['memberIndex']) || !isset($body['volume'])) {
        return json(array("status" => "error", "message" => "Missing groupId, memberIndex, or volume"));
    }

    $groupId = intval($body['groupId']);
    $memberIndex = intval($body['memberIndex']);
    $volumePct = max(0, min(100, intval($body['volume'])));
    // A mute is a zero on the same level, with the saved percentage left alone
    // so unmuting restores it.  This used to apply $volumePct either way, so
    // muting a member persisted the flag and changed nothing anyone could hear.
    $isMuteToggle = isset($body['mute']);
    $muted = $isMuteToggle ? (bool) $body['mute'] : false;
    $volumeLinear = round(($muted ? 0 : $volumePct) / 100.0, 3);

    // Load input groups config to resolve the node name
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-input-groups.json";
    if (!file_exists($configFile)) {
        return json(array("status" => "error", "message" => "No input groups configured"));
    }

    $data = json_decode(file_get_contents($configFile), true);
    if (!is_array($data) || !isset($data['inputGroups'])) {
        return json(array("status" => "error", "message" => "Invalid input groups config"));
    }

    // Find the input group and member
    $targetGroup = null;
    foreach ($data['inputGroups'] as $ig) {
        if (isset($ig['id']) && intval($ig['id']) === $groupId) {
            $targetGroup = $ig;
            break;
        }
    }

    if (!$targetGroup) {
        return json(array("status" => "error", "message" => "Input group $groupId not found"));
    }

    if (!isset($targetGroup['members'][$memberIndex])) {
        return json(array("status" => "error", "message" => "Member index $memberIndex not found"));
    }

    $mbr = $targetGroup['members'][$memberIndex];
    $mbrType = isset($mbr['type']) ? $mbr['type'] : '';

    // Build the expected loopback node name (must match GeneratePipeWireInputGroupsConfig)
    $groupName = isset($targetGroup['name']) ? $targetGroup['name'] : "Input Group";
    $mbrName = isset($mbr['name']) ? $mbr['name'] : "Member $memberIndex";

    // fppd_stream members: primary group has no loopback (volume via fppd),
    // non-primary groups have a fan-out loopback whose name uses sourceId
    $sourceId = isset($mbr['sourceId']) ? $mbr['sourceId'] : 'fppd_stream_1';
    $loopbackNodeName = InputGroupMemberLoopbackName($groupId, $mbr, $memberIndex);

    // Find the PipeWire node ID for this loopback
    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp";
    $raw = shell_exec($SUDO . " " . $env . " timeout 5 pw-dump 2>/dev/null");
    if (empty($raw)) {
        return json(array("status" => "error", "message" => "Cannot connect to PipeWire"));
    }

    $objects = json_decode($raw, true);
    if (!is_array($objects)) {
        return json(array("status" => "error", "message" => "Invalid PipeWire dump"));
    }

    $nodeIds = pw_find_loopback_level_nodes($objects, $loopbackNodeName);

    if (empty($nodeIds) && $mbrType === 'fppd_stream') {
        // No loopback, because this stream feeds only this one bus:
        // GeneratePipeWireInputGroupsConfig() lets fppd's sink connect straight
        // to the combine-stream and only builds a tee and per-group loopbacks
        // once a stream fans out to two or more groups.  There is therefore no
        // send stage between this source and this bus to move.
        //
        // The one level that does exist is fppd's own, inside the stream -- but
        // that is the source's level, the media stream slot fader, and driving
        // it from here would make a per-bus send silently turn the source down
        // for every bus it feeds.  A source, its send into a bus and the bus's
        // own output are three separate stages; say what is missing instead of
        // borrowing one of the others.
        $slot = 1;
        if (preg_match('/fppd_stream_(\d+)/', $sourceId, $slotMatch)) {
            $slot = intval($slotMatch[1]);
        }
        return json(array(
            "status" => "error",
            "message" => "$sourceId feeds this bus directly, so it has no send level of its own."
                . " Set the source on media stream slot $slot, or the bus output on this group.",
            "nodeName" => $sourceId,
            "slot" => $slot,
            "directToBus" => true
        ));
    }

    if (empty($nodeIds)) {
        return json(array("status" => "error", "message" => "Loopback node '$loopbackNodeName' not found in PipeWire (is it muted or not applied?)"));
    }

    // Move the playback side's level.  channelVolumes rather than
    // channelmix.volume -- see pw_set_node_volume_linear().
    $success = false;
    foreach ($nodeIds as $nid => $channels) {
        if (pw_set_node_volume_linear($nid, $volumeLinear, $channels)) {
            $success = true;
        }
    }

    $saved = PersistInputGroupMemberVolume($configFile, $groupId, $memberIndex, $volumePct, $isMuteToggle, $muted, $mbr);
    $what = $isMuteToggle
        ? ($muted ? "Muted $loopbackNodeName" : "Unmuted $loopbackNodeName at {$volumePct}%")
        : "Volume set to {$volumePct}% on $loopbackNodeName";

    $answer = array(
        "status" => $success ? "OK" : "error",
        "message" => $success ? $what : "Failed to set volume on PipeWire node",
        "nodeName" => $loopbackNodeName,
        "volume" => $volumePct,
        "volumeLinear" => $volumeLinear
    );
    if (!$saved)
        return pw_not_saved_warning($configFile, $answer, $success);
    return json($answer);
}

/////////////////////////////////////////////////////////////////////////////
// Persist a stream slot volume so it survives an fppd restart / reboot.
// All five slots are stored: a slot's fader is its own stage, independent of
// the master (which is applied downstream on the output sinks).
// KEEP IN SYNC with savedStreamSlotVolume() in StreamSlotManager.cpp.
function SaveStreamSlotVolume($slot, $volume)
{
    global $settings;

    if ($slot < 1 || $slot > 5)
        return;

    $configFile = $settings['mediaDirectory'] . "/config/pipewire-stream-slots.json";
    return pw_update_json_file($configFile, function (&$data) use ($slot, $volume) {
        if (!is_array($data) || !isset($data['slots']) || !is_array($data['slots'])) {
            $data = array("slots" => array());
        }
        $data['slots'][strval($slot)] = intval($volume);
        return true;
    }, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES);
}

/////////////////////////////////////////////////////////////////////////////
// GET /api/pipewire/audio/stream/volumes
// Returns the persisted per-slot volumes, e.g. { "slots": { "2": 80 } }.
// Slots with no saved value are simply absent; callers default them to 100.
function GetStreamSlotVolumes()
{
    global $settings;

    $configFile = $settings['mediaDirectory'] . "/config/pipewire-stream-slots.json";
    if (file_exists($configFile)) {
        $data = json_decode(file_get_contents($configFile), true);
        if (is_array($data) && isset($data['slots'])) {
            return json($data);
        }
    }
    return json(array("slots" => array()));
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/audio/stream/volume
// Set volume on a specific fppd stream slot (1-5).
// Body: { "slot": 1, "volume": 80 }
// Uses fppd's own volume control via HTTP command API.
function SetStreamSlotVolume($bodyOverride = null)
{
    $body = pw_volume_body($bodyOverride);
    if (!$body || !isset($body['slot']) || !isset($body['volume'])) {
        return json(array("status" => "error", "message" => "Missing slot or volume"));
    }

    $slot = max(1, min(5, intval($body['slot'])));
    $volume = max(0, min(100, intval($body['volume'])));

    // Save first: a slot's node only exists while that stream is playing, so a
    // volume set for an idle slot must still be remembered and applied when it
    // next starts rather than being reported as a failure.
    $saved = SaveStreamSlotVolume($slot, $volume);

    // Every slot goes through fppd's own Set Slot Volume command, which applies
    // it to that stream's volume stage.
    //
    // Slot 1 used to be special-cased to the global "Volume Set" instead, which
    // made it a second control for the master rather than a fader of its own --
    // moving slot 1 moved the master with it. It is an ordinary slot now; the
    // master is applied downstream on the output sinks and multiplies with it.
    //
    // This is also the same stage StreamSlotManager restores from the saved
    // value when a stream starts, so a live change and a restored one cannot
    // stack on top of each other the way a separate pw-cli node property would.
    $cmd = array("command" => "Set Slot Volume", "args" => array(strval($slot), strval($volume)));

    $ch = curl_init("http://127.0.0.1:32322/command");
    curl_setopt($ch, CURLOPT_POST, 1);
    curl_setopt($ch, CURLOPT_POSTFIELDS, json_encode($cmd));
    curl_setopt($ch, CURLOPT_HTTPHEADER, array('Content-Type: application/json'));
    curl_setopt($ch, CURLOPT_RETURNTRANSFER, true);
    curl_setopt($ch, CURLOPT_TIMEOUT, 3);
    $result = curl_exec($ch);
    $code = curl_getinfo($ch, CURLINFO_HTTP_CODE);
    curl_close($ch);

    if ($result === false || $code !== 200) {
        return json(array("status" => "error", "slot" => $slot,
            "message" => "fppd did not accept the slot volume command (HTTP $code)"));
    }

    // An idle slot has no stream to apply to: fppd accepts it for the slot's
    // next start, and its answer says so.
    $answer = array("status" => "OK", "slot" => $slot, "volume" => $volume,
        "message" => trim($result));
    if ($saved === false)
        return pw_not_saved_warning('pipewire-stream-slots.json', $answer, true);
    return json($answer);
}

/////////////////////////////////////////////////////////////////////////////
// GET /api/pipewire/audio/node-states
// Returns { "<nodeName>": "running"|"idle"|"suspended"|"error", ... } for every
// node currently in the PipeWire graph.  Drives the mixer's per-channel
// activity LEDs: a node only reaches "running" while PipeWire is actually
// processing audio through it.  Coarse (presence, not level) but free -- it is
// one more consumer of the same pw-dump the volume setters already shell.
function GetPipeWireNodeStates()
{
    global $SUDO;

    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp";
    $raw = shell_exec($SUDO . " " . $env . " pw-dump 2>/dev/null");
    if (empty($raw)) {
        return json(array("status" => "error", "message" => "Cannot connect to PipeWire", "nodes" => array()));
    }

    $objects = json_decode($raw, true);
    if (!is_array($objects)) {
        return json(array("status" => "error", "message" => "Invalid PipeWire dump", "nodes" => array()));
    }

    $nodes = array();
    $targets = array();
    foreach ($objects as $obj) {
        if (!isset($obj['type']) || $obj['type'] !== 'PipeWire:Interface:Node')
            continue;
        $props = isset($obj['info']['props']) ? $obj['info']['props'] : array();
        $nm = isset($props['node.name']) ? $props['node.name'] : '';
        if ($nm === '')
            continue;
        $nodes[$nm] = isset($obj['info']['state']) ? $obj['info']['state'] : 'unknown';
        if (isset($props['node.target'])) {
            $targets[$nm] = $props['node.target'];
        }
    }

    return json(array(
        "status" => "OK",
        "nodes" => $nodes,
        "entities" => PipeWireEntityStates($nodes, $targets)
    ));
}

// Map each addressable mixer control to the state of the node that actually
// carries its audio, keyed the same way as GET /api/pipewire/audio/targets.
//
// Resolved here rather than in the browser because the node-naming rules
// (loopbacks, effect chains, combine-stream outputs) already live in this file
// and are not guessable from the group config alone -- an input group's bus is
// fpp_input_<slug> or fpp_route_ig_<id> depending on whether it has effects,
// and a routing path is an internal combine-stream output identified by its
// node.target rather than by name.
function PipeWireEntityStates($nodes, $targets)
{
    global $settings;

    $entities = array();

    for ($slot = 1; $slot <= 5; $slot++) {
        $nm = "fppd_stream_$slot";
        $entities["slot:$slot"] = isset($nodes[$nm]) ? $nodes[$nm] : 'unknown';
    }

    $groupsFile = $settings['mediaDirectory'] . "/config/pipewire-audio-groups.json";
    $ogNodeById = array();
    if (file_exists($groupsFile)) {
        $data = json_decode(file_get_contents($groupsFile), true);
        if (is_array($data) && isset($data['groups'])) {
            foreach ($data['groups'] as $group) {
                $groupId = isset($group['id']) ? intval($group['id']) : 0;
                $groupNode = 'fpp_group_' . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower(isset($group['name']) ? $group['name'] : 'Group'));
                $ogNodeById[$groupId] = $groupNode;
                $entities["sink:$groupNode"] = isset($nodes[$groupNode]) ? $nodes[$groupNode] : 'unknown';
                if (!isset($group['members']))
                    continue;
                foreach ($group['members'] as $member) {
                    $cardId = isset($member['cardId']) ? $member['cardId'] : '';
                    if ($cardId === '')
                        continue;
                    $fxNode = 'fpp_fx_g' . $groupId . '_' . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($cardId));
                    $entities["sink:$fxNode"] = isset($nodes[$fxNode]) ? $nodes[$fxNode] : 'unknown';
                }
            }
        }
    }

    $inputFile = $settings['mediaDirectory'] . "/config/pipewire-input-groups.json";
    if (!file_exists($inputFile)) {
        return $entities;
    }
    $igData = json_decode(file_get_contents($inputFile), true);
    if (!is_array($igData) || !isset($igData['inputGroups'])) {
        return $entities;
    }

    foreach ($igData['inputGroups'] as $ig) {
        $igId = isset($ig['id']) ? intval($ig['id']) : 0;
        $igName = isset($ig['name']) ? $ig['name'] : '';
        $hasEffects = isset($ig['effects']['eq']['enabled']) && $ig['effects']['eq']['enabled']
            && isset($ig['effects']['eq']['bands']) && !empty($ig['effects']['eq']['bands']);
        $busNode = $hasEffects ? "fpp_route_ig_$igId"
            : "fpp_input_" . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($igName));
        $busState = isset($nodes[$busNode]) ? $nodes[$busNode] : 'unknown';

        // Members: a member gets its own loopback only when it is not the
        // primary fppd stream (that one feeds the bus directly, with no node of
        // its own), so fall back to the bus it feeds rather than showing a
        // control that can never light up.
        if (isset($ig['members'])) {
            foreach ($ig['members'] as $idx => $mbr) {
                $mbrType = isset($mbr['type']) ? $mbr['type'] : '';
                $loopback = InputGroupMemberLoopbackName($igId, $mbr, $idx);
                $state = null;
                foreach (array($loopback, "output.$loopback", "input.$loopback") as $cand) {
                    if (isset($nodes[$cand])) {
                        $state = $nodes[$cand];
                        break;
                    }
                }
                if ($state === null && $mbrType === 'fppd_stream') {
                    // No loopback of its own -- report the source stream itself,
                    // which is exactly what this control is riding on.
                    $srcNode = isset($mbr['sourceId']) ? $mbr['sourceId'] : 'fppd_stream_1';
                    $state = isset($nodes[$srcNode]) ? $nodes[$srcNode] : $busState;
                }
                $entities["input:$igId:$idx"] = $state === null ? $busState : $state;
            }
        }

        // Routing paths: the combine-stream's internal output for a given
        // destination, by the same test SetRoutingPathVolume() uses to find
        // the node it writes.
        foreach ($ogNodeById as $ogId => $ogNode) {
            $state = 'unknown';
            foreach ($nodes as $nm => $st) {
                if (!isset($targets[$nm]) || $targets[$nm] !== $ogNode)
                    continue;
                if (!pw_is_combine_stream($nm, $busNode, $ogNode))
                    continue;
                $state = $st;
                break;
            }
            $entities["route:$igId:$ogId"] = $state;
        }
    }

    return $entities;
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/audio/meters
// Body: { "nodes": ["fpp_group_x", ...], "ttl": 6000 }
//
// Passthrough to fppd, which owns the metering pipelines. The levels come back
// to the browser over the /fppdws WebSocket, not through here -- this only says
// which nodes to meter, and has to be re-posted to keep them alive so metering
// stops on its own when a page goes away.
function SetPipeWireAudioMeters()
{
    $body = file_get_contents('php://input');

    $ch = curl_init("http://127.0.0.1:32322/fppd/meters");
    curl_setopt($ch, CURLOPT_POST, 1);
    curl_setopt($ch, CURLOPT_POSTFIELDS, $body);
    curl_setopt($ch, CURLOPT_HTTPHEADER, array('Content-Type: application/json'));
    curl_setopt($ch, CURLOPT_RETURNTRANSFER, true);
    curl_setopt($ch, CURLOPT_TIMEOUT, 3);
    $result = curl_exec($ch);
    $code = curl_getinfo($ch, CURLINFO_HTTP_CODE);
    curl_close($ch);

    if ($result === false || $code !== 200) {
        return json(array("status" => "ERROR", "message" => "fppd did not accept the meter subscription"));
    }
    return json(array("status" => "OK"));
}

/////////////////////////////////////////////////////////////////////////////
// GET /api/pipewire/audio/preview?node=<nodeName>
// Streams a node's monitor source back to the browser as MP3 so the user can
// audition one output without leaving the page.
//
// parec reads the sink's .monitor source; ffmpeg transcodes the raw PCM to MP3
// (both are already FPP dependencies).  Only one preview may run at a time and
// it is capped at PREVIEW_MAX_SECONDS -- these are real transcoding processes
// on what is often a Pi, so they must not be able to accumulate.
function GetPipeWireAudioPreview()
{
    global $SUDO, $settings;

    define('PREVIEW_MAX_SECONDS', 120);

    $node = isset($_GET['node']) ? $_GET['node'] : '';
    // Interpolated into a shell command; PipeWire node names are plain
    // identifiers, so anything else is a reason to refuse rather than to quote
    // harder.
    if ($node === '' || preg_match('/[^a-zA-Z0-9_.\-]/', $node)) {
        http_response_code(400);
        return json(array("status" => "ERROR", "message" => "Invalid or missing node name"));
    }

    // Only one preview at a time, but keyed on the node: a browser routinely
    // opens more than one request for a single media element (an initial fetch
    // then a ranged or retried one), and killing the previous stream on every
    // request tore down the very stream that element was playing. Switching to
    // a different output still stops the old one, which is the behaviour that
    // actually matters; a duplicate for the same node is transient -- the
    // abandoned one dies when its client goes away, and the runtime cap bounds
    // it regardless.
    //
    // Under the media dir, not /run: the pid is written by the sudo'd shell
    // (root) but has to be removed by this script running as the web user, and
    // unlinking needs write permission on the containing directory.
    $lockFile = $settings['mediaDirectory'] . '/tmp/pipewire-preview.pid';
    $prev = trim(strval(@file_get_contents($lockFile)));
    if ($prev !== '') {
        $parts = explode(' ', $prev, 2);
        $prevNode = isset($parts[1]) ? trim($parts[1]) : '';
        if ($prevNode !== $node) {
            PipeWirePreviewKill($parts[0]);
            @unlink($lockFile);
        }
    }

    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp PULSE_RUNTIME_PATH=/run/pipewire-fpp/pulse";
    $monitor = escapeshellarg($node . '.monitor');

    // setsid gives the pipeline its own process group so one signal takes down
    // both halves; timeout is the backstop if the client never disconnects.
    //
    // The group id is recorded by the spawned shell itself ($$ under setsid is
    // the new group leader).  proc_get_status() cannot be used for this: it
    // reports the setsid wrapper, whose group is still the web server's -- so
    // signalling it killed the wrong group (in testing, the request doing the
    // killing rather than the stream being replaced).
    // The flags all exist to get audio moving promptly; without them a live
    // audition sat silent for ~5s and then burst.  The big one is
    // -analyzeduration/-probesize: ffmpeg's default is to probe 5 seconds of
    // input before producing anything, which is pure latency on a raw stream
    // whose format is already fully specified on the command line.
    // -flush_packets/-nobuffer stop the muxer hoarding frames, and parec's
    // short latency keeps the capture side from adding its own delay.
    $pipeline = "parec --latency-msec=100 -d $monitor --format=s16le --rate=48000 --channels=2 --raw | " .
        "ffmpeg -loglevel quiet -analyzeduration 0 -probesize 32 -fflags +nobuffer -flush_packets 1 " .
        "-f s16le -ar 48000 -ac 2 -i pipe:0 -f mp3 -b:a 128k pipe:1";
    // The shell records its own group id, then removes the pid file on the way
    // out -- whether it finishes, hits the timeout, or is signalled when a new
    // preview replaces it.  Cleanup belongs here rather than only in PHP: the
    // file is root-owned, and an aborted request cannot be relied on to run its
    // own teardown.  No exec, so the trap survives to fire.
    // Record the process GROUP id, not $$. setsid forks when its caller is
    // already a group leader (which the shell proc_open spawns is), so $$ is a
    // member of the new group rather than its leader -- and "kill -- -$$" then
    // names a group that does not exist and silently signals nothing, which is
    // why switching preview never actually stopped the previous stream.
    // --foreground matters: GNU timeout otherwise runs the pipeline in a process
    // group of its own, so the group recorded here would not contain parec or
    // ffmpeg and signalling it did nothing at all.
    //
    // "kill -TERM 0" signals this shell's whole group, which is what actually
    // tears the pipeline down -- on the way out normally, and from the trap
    // when a different preview replaces this one.
    $inner = "echo \"\$(ps -o pgid= -p \$\$ | tr -d ' ') " . $node . "\" > " . $lockFile . "; " .
        "trap 'rm -f " . $lockFile . "; trap - TERM; kill -TERM 0' TERM INT HUP; " .
        "timeout --foreground " . PREVIEW_MAX_SECONDS . " sh -c " . escapeshellarg($pipeline) . "; " .
        "rm -f " . $lockFile . "; trap - TERM; kill -TERM 0";
    $cmd = "setsid " . $SUDO . " " . $env . " sh -c " . escapeshellarg($inner);

    $descriptors = array(1 => array('pipe', 'w'), 2 => array('file', '/dev/null', 'w'));
    $proc = proc_open($cmd, $descriptors, $pipes);
    if (!is_resource($proc)) {
        http_response_code(500);
        return json(array("status" => "ERROR", "message" => "Could not start preview"));
    }

    // Learn our own group id once the shell has written it, so cleanup below
    // signals this stream and not whichever one replaced it.
    $myPid = 0;
    for ($i = 0; $i < 20 && $myPid <= 0; $i++) {
        usleep(50000);
        $myPid = intval(strtok(trim(strval(@file_get_contents($lockFile))), ' '));
    }

    // A disconnecting client aborts the script outright, so the teardown after
    // the read loop is not guaranteed to run.  Shutdown functions still do.
    register_shutdown_function(function () use ($myPid, $lockFile) {
        PipeWirePreviewKill($myPid);
        if ($myPid > 0 && intval(strtok(trim(strval(@file_get_contents($lockFile))), ' ')) === $myPid) {
            @unlink($lockFile);
        }
    });

    // Unbuffered passthrough: this response never ends on its own, so nothing
    // downstream may try to accumulate it.
    while (ob_get_level() > 0) {
        ob_end_clean();
    }
    header('Content-Type: audio/mpeg');
    header('Cache-Control: no-store');
    header('X-Accel-Buffering: no');
    ignore_user_abort(false);

    // Small reads, unbuffered: fread() on a pipe blocks until it can fill the
    // requested length, so a large buffer here shows up as several seconds of
    // silence before the browser gets its first frame.
    stream_set_read_buffer($pipes[1], 0);
    $start = time();
    while (!feof($pipes[1])) {
        $chunk = fread($pipes[1], 1024);
        if ($chunk === false || $chunk === '') {
            break;
        }
        echo $chunk;
        flush();
        // Closing the modal or hitting stop drops the connection; tear the
        // pipeline down immediately rather than waiting out the timeout.
        if (connection_aborted() || (time() - $start) > PREVIEW_MAX_SECONDS) {
            break;
        }
    }

    fclose($pipes[1]);
    proc_close($proc);
    // Teardown (signalling the group, clearing the lock only if it is still
    // ours) is handled by the shutdown function registered above, so it also
    // happens when the client disconnects mid-stream.
    exit;
}

// Signal a preview pipeline's whole process group.  Guarded rather than
// trusting the caller: a bad value here would signal an unrelated group, and
// pid 0 / negative would signal the web server's own.
function PipeWirePreviewKill($pid)
{
    global $SUDO;

    $pid = intval(trim(strval($pid)));
    if ($pid <= 1) {
        return;
    }
    // A stale pid file can outlive its process, and pids get recycled -- so
    // confirm this really is one of our capture pipelines before signalling
    // its whole process group.
    $cmdline = @file_get_contents("/proc/$pid/cmdline");
    if ($cmdline === false || strpos($cmdline, 'parec') === false) {
        return;
    }
    @exec($SUDO . " kill -TERM -" . $pid . " 2>/dev/null");
}

/////////////////////////////////////////////////////////////////////////////
// GET /api/pipewire/audio/targets
// Flat { "<targetKey>": "<label>" } map of everything the volume API can
// address, for API discoverability and to populate the optional "target"
// dropdown on the Volume Set / Volume Adjust commands.  The object-map shape is
// what fpp.js's contentListUrl handling expects (key posted, value displayed).
function GetPipeWireVolumeTargets()
{
    global $settings;

    $targets = array();

    for ($slot = 1; $slot <= 5; $slot++) {
        $targets["slot:$slot"] = "Stream Slot $slot";
    }

    $groupsFile = $settings['mediaDirectory'] . "/config/pipewire-audio-groups.json";
    if (file_exists($groupsFile)) {
        $data = json_decode(file_get_contents($groupsFile), true);
        if (is_array($data) && isset($data['groups'])) {
            foreach ($data['groups'] as $group) {
                $groupName = isset($group['name']) ? $group['name'] : 'Group';
                $groupId = isset($group['id']) ? intval($group['id']) : 0;
                $groupNode = 'fpp_group_' . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($groupName));
                $targets["sink:$groupNode"] = "Output Group: $groupName";
                if (!isset($group['members']))
                    continue;
                foreach ($group['members'] as $member) {
                    $cardId = isset($member['cardId']) ? $member['cardId'] : '';
                    if ($cardId === '')
                        continue;
                    $fxNode = 'fpp_fx_g' . $groupId . '_' . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($cardId));
                    $targets["sink:$fxNode"] = "  $groupName / $cardId";
                }
            }
        }
    }

    $inputFile = $settings['mediaDirectory'] . "/config/pipewire-input-groups.json";
    if (file_exists($inputFile)) {
        $data = json_decode(file_get_contents($inputFile), true);
        if (is_array($data) && isset($data['inputGroups'])) {
            $ogNames = array();
            if (isset($groupsFile) && file_exists($groupsFile)) {
                $ogData = json_decode(file_get_contents($groupsFile), true);
                if (is_array($ogData) && isset($ogData['groups'])) {
                    foreach ($ogData['groups'] as $og) {
                        $ogNames[intval($og['id'])] = isset($og['name']) ? $og['name'] : 'Group';
                    }
                }
            }
            foreach ($data['inputGroups'] as $ig) {
                $igId = isset($ig['id']) ? intval($ig['id']) : 0;
                $igName = isset($ig['name']) ? $ig['name'] : "Input Group $igId";
                if (isset($ig['members'])) {
                    foreach ($ig['members'] as $idx => $mbr) {
                        $mbrName = isset($mbr['name']) ? $mbr['name'] : "Member $idx";
                        $targets["input:$igId:$idx"] = "$igName / $mbrName";
                    }
                }
                if (isset($ig['outputs'])) {
                    foreach ($ig['outputs'] as $ogId) {
                        $ogId = intval($ogId);
                        $ogName = isset($ogNames[$ogId]) ? $ogNames[$ogId] : "Group $ogId";
                        $targets["route:$igId:$ogId"] = "$igName \u{2192} $ogName";
                    }
                }
            }
        }
    }

    return json($targets);
}

/////////////////////////////////////////////////////////////////////////////
// GET /api/pipewire/audio/stream/status
// Returns status for all 5 stream slots (active/idle, media filename, timing).
function GetStreamSlotStatus()
{
    $result = array();

    // Query fppd status. No /api prefix: that is added by Apache for the PHP
    // API and is a 404 on fppd's own server, so this fetched nothing and every
    // slot reported empty media details.
    $ch = curl_init("http://127.0.0.1:32322/fppd/status");
    curl_setopt($ch, CURLOPT_RETURNTRANSFER, true);
    curl_setopt($ch, CURLOPT_TIMEOUT, 3);
    $raw = curl_exec($ch);
    curl_close($ch);

    $fppStatus = !empty($raw) ? json_decode($raw, true) : array();

    // Build slot status from PipeWire graph
    global $SUDO;
    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp";
    $pwRaw = shell_exec($SUDO . " " . $env . " pw-dump 2>/dev/null");
    $pwObjects = !empty($pwRaw) ? json_decode($pwRaw, true) : array();

    for ($slot = 1; $slot <= 5; $slot++) {
        $nodeName = "fppd_stream_$slot";
        $nodeDesc = "FPP Media Stream $slot";
        $slotInfo = array(
            "slot" => $slot,
            "nodeName" => $nodeName,
            "nodeDescription" => $nodeDesc,
            "status" => "idle",
            "mediaFilename" => "",
        );

        // Check if the PipeWire node exists (i.e. stream is active)
        if (is_array($pwObjects)) {
            foreach ($pwObjects as $obj) {
                $type = isset($obj['type']) ? $obj['type'] : '';
                if ($type !== 'PipeWire:Interface:Node')
                    continue;
                $props = isset($obj['info']['props']) ? $obj['info']['props'] : array();
                $nm = isset($props['node.name']) ? $props['node.name'] : '';
                if ($nm === $nodeName) {
                    $slotInfo['status'] = 'playing';
                    break;
                }
            }
        }

        // Slot 1 gets extra info from fppd status. fppd reports the playing
        // media as current_song; media_filename is not a key it emits, so the
        // filename was always blank even once the status fetch worked.
        $nowPlaying = '';
        if (!empty($fppStatus['current_song'])) {
            $nowPlaying = $fppStatus['current_song'];
        } elseif (!empty($fppStatus['media_filename'])) {
            $nowPlaying = $fppStatus['media_filename'];
        }
        if ($slot === 1 && $nowPlaying !== '') {
            $slotInfo['status'] = 'playing';
            $slotInfo['mediaFilename'] = $nowPlaying;
            if (isset($fppStatus['seconds_elapsed']))
                $slotInfo['secondsElapsed'] = intval($fppStatus['seconds_elapsed']);
            if (isset($fppStatus['seconds_remaining']))
                $slotInfo['secondsRemaining'] = intval($fppStatus['seconds_remaining']);
        }

        $result[] = $slotInfo;
    }

    return json($result);
}

/////////////////////////////////////////////////////////////////////////////
// GET /api/pipewire/audio/routing
// Returns the full routing matrix: input groups × output groups with per-path settings
function GetRoutingMatrix()
{
    global $settings;

    $inputGroupsFile = $settings['mediaDirectory'] . "/config/pipewire-input-groups.json";
    $outputGroupsFile = $settings['mediaDirectory'] . "/config/pipewire-audio-groups.json";

    $inputGroups = array();
    if (file_exists($inputGroupsFile)) {
        $data = json_decode(file_get_contents($inputGroupsFile), true);
        if (is_array($data) && isset($data['inputGroups'])) {
            $inputGroups = $data['inputGroups'];
        }
    }

    $outputGroups = array();
    if (file_exists($outputGroupsFile)) {
        $data = json_decode(file_get_contents($outputGroupsFile), true);
        if (is_array($data) && isset($data['groups'])) {
            $outputGroups = $data['groups'];
        }
    }

    // Build matrix
    $matrix = array();
    foreach ($inputGroups as $ig) {
        if (!isset($ig['enabled']) || !$ig['enabled'])
            continue;
        $igId = isset($ig['id']) ? intval($ig['id']) : 0;
        $outputs = isset($ig['outputs']) ? $ig['outputs'] : array();
        $routing = isset($ig['routing']) ? $ig['routing'] : array();
        $hasEffects = isset($ig['effects']['eq']['enabled']) && $ig['effects']['eq']['enabled']
            && isset($ig['effects']['eq']['bands']) && !empty($ig['effects']['eq']['bands']);

        $paths = array();
        foreach ($outputGroups as $og) {
            if (!isset($og['enabled']) || !$og['enabled'])
                continue;
            $ogId = isset($og['id']) ? intval($og['id']) : 0;
            $connected = in_array($ogId, $outputs);
            $pathKey = strval($ogId);
            $volume = 100;
            $mute = false;
            if (isset($routing[$pathKey])) {
                $volume = isset($routing[$pathKey]['volume']) ? intval($routing[$pathKey]['volume']) : 100;
                $mute = isset($routing[$pathKey]['mute']) && $routing[$pathKey]['mute'];
            }
            $paths[] = array(
                'outputGroupId' => $ogId,
                'outputGroupName' => isset($og['name']) ? $og['name'] : 'Group ' . $ogId,
                'connected' => $connected,
                'volume' => $volume,
                'mute' => $mute
            );
        }

        $matrix[] = array(
            'inputGroupId' => $igId,
            'inputGroupName' => isset($ig['name']) ? $ig['name'] : 'Input ' . $igId,
            'channels' => isset($ig['channels']) ? intval($ig['channels']) : 2,
            'hasEffects' => $hasEffects,
            'effects' => isset($ig['effects']) ? $ig['effects'] : array(),
            'paths' => $paths
        );
    }

    return json(array(
        'inputGroups' => array_map(function ($ig) {
            return array(
                'id' => isset($ig['id']) ? intval($ig['id']) : 0,
                'name' => isset($ig['name']) ? $ig['name'] : '',
                'enabled' => isset($ig['enabled']) && $ig['enabled']
            );
        }, $inputGroups),
        'outputGroups' => array_map(function ($og) {
            return array(
                'id' => isset($og['id']) ? intval($og['id']) : 0,
                'name' => isset($og['name']) ? $og['name'] : '',
                'enabled' => isset($og['enabled']) && $og['enabled']
            );
        }, $outputGroups),
        'matrix' => $matrix
    ));
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/audio/routing
// Save routing matrix (per-path volume, mute, connections).  A path that is not
// in the body is left as it was.
// Body: { "routes": [{ "inputGroupId": 1, "outputGroupId": 2, "connected": true, "volume": 80, "mute": false }] }
function SaveRoutingMatrix()
{
    global $settings;
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-input-groups.json";

    $body = json_decode(file_get_contents('php://input'), true);
    if (!$body || !isset($body['routes'])) {
        http_response_code(400);
        return json(array("status" => "error", "message" => "Missing routes array"));
    }

    if (!file_exists($configFile)) {
        return json(array("status" => "error", "message" => "No input groups configured"));
    }

    $data = json_decode(file_get_contents($configFile), true);
    if (!is_array($data) || !isset($data['inputGroups'])) {
        return json(array("status" => "error", "message" => "Invalid input groups config"));
    }

    // Group routes by input group
    $routesByIg = array();
    foreach ($body['routes'] as $route) {
        $igId = intval($route['inputGroupId']);
        if (!isset($routesByIg[$igId])) {
            $routesByIg[$igId] = array();
        }
        $routesByIg[$igId][] = $route;
    }

    // Routes to an output group that the request doesn't name are kept: the page
    // shows, and sends, only the groups that are on.  A deleted group's go.
    $groupIds = array();
    $audioData = json_decode((string) @file_get_contents($settings['mediaDirectory'] . "/config/pipewire-audio-groups.json"), true);
    foreach (isset($audioData['groups']) && is_array($audioData['groups']) ? $audioData['groups'] : array() as $og) {
        $groupIds[] = isset($og['id']) ? intval($og['id']) : 0;
    }

    // Update each input group's outputs and routing
    $saved = pw_update_json_file($configFile, function (&$data) use ($routesByIg, $groupIds) {
        if (!is_array($data) || !isset($data['inputGroups']) || !is_array($data['inputGroups'])) {
            return false;
        }
        foreach ($data['inputGroups'] as &$ig) {
            $igId = isset($ig['id']) ? intval($ig['id']) : 0;
            if (!isset($routesByIg[$igId]))
                continue;

            $sent = array_map(function ($route) {
                return intval($route['outputGroupId']);
            }, $routesByIg[$igId]);
            $kept = array_diff($groupIds, $sent);
            $outputs = array_values(array_intersect(array_map('intval', isset($ig['outputs']) ? (array) $ig['outputs'] : array()), $kept));
            $routing = array_intersect_key(isset($ig['routing']) ? (array) $ig['routing'] : array(), array_flip($kept));
            foreach ($routesByIg[$igId] as $route) {
                $ogId = intval($route['outputGroupId']);
                $connected = isset($route['connected']) && $route['connected'];
                $volume = isset($route['volume']) ? max(0, min(100, intval($route['volume']))) : 100;
                $mute = isset($route['mute']) && $route['mute'];

                if ($connected) {
                    $outputs[] = $ogId;
                }
                // Always store per-path settings (even if not connected, preserve volume)
                $routing[strval($ogId)] = array('volume' => $volume, 'mute' => $mute);
            }

            $ig['outputs'] = $outputs;
            $ig['routing'] = $routing;
        }
        unset($ig);
        return true;
    }, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES);
    if (!$saved)
        return pw_not_saved_response($configFile);
    GenerateBackupViaAPI('Routing matrix was modified.');

    return json(array("status" => "OK", "message" => "Routing matrix saved"));
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/audio/routing/volume
// Real-time per-path volume adjustment
// Body: { "inputGroupId": 1, "outputGroupId": 2, "volume": 75 }
function SetRoutingPathVolume($bodyOverride = null)
{
    global $SUDO, $settings;

    $body = pw_volume_body($bodyOverride);
    if (!$body || !isset($body['inputGroupId']) || !isset($body['outputGroupId']) || !isset($body['volume'])) {
        return json(array("status" => "error", "message" => "Missing inputGroupId, outputGroupId, or volume"));
    }

    $igId = intval($body['inputGroupId']);
    $ogId = intval($body['outputGroupId']);
    $volumePct = max(0, min(100, intval($body['volume'])));
    // A mute is applied as a zero on the same channelmix.volume prop -- there
    // is no separate mute control on a combine-stream's internal output -- so
    // the saved volume is left alone and restored on unmute.
    $isMuteToggle = isset($body['mute']);
    $muted = $isMuteToggle ? (bool) $body['mute'] : false;
    $volumeLinear = round(($isMuteToggle && $muted ? 0 : $volumePct) / 100.0, 3);

    // Load configs to resolve node names
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-input-groups.json";
    $outputGroupsFile = $settings['mediaDirectory'] . "/config/pipewire-audio-groups.json";

    if (!file_exists($configFile) || !file_exists($outputGroupsFile)) {
        return json(array("status" => "error", "message" => "Config files not found"));
    }

    $igData = json_decode(file_get_contents($configFile), true);
    $ogData = json_decode(file_get_contents($outputGroupsFile), true);

    // Find input group
    $routingNodeName = InputGroupRoutingNodeName(array('id' => $igId));
    foreach ($igData['inputGroups'] as $ig) {
        if (intval($ig['id']) === $igId) {
            $routingNodeName = InputGroupRoutingNodeName($ig);
            break;
        }
    }

    // Find output group node name
    $ogNodeName = '';
    foreach ($ogData['groups'] as $og) {
        if (intval($og['id']) === $ogId) {
            $ogName = isset($og['name']) ? $og['name'] : 'Group';
            $ogNodeName = "fpp_group_" . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($ogName));
            break;
        }
    }

    if (empty($ogNodeName)) {
        return json(array("status" => "error", "message" => "Output group not found"));
    }

    // The combine-stream that routes to output groups is either:
    // - fpp_input_<name> (no effects) or fpp_route_ig_<id> (with effects)
    // Find the internal combine-stream output that targets this output group
    // The internal stream name pattern: <combine_name>.<target_name>
    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp";
    $raw = shell_exec($SUDO . " " . $env . " timeout 5 pw-dump 2>/dev/null");
    if (empty($raw)) {
        return json(array("status" => "error", "message" => "Cannot connect to PipeWire"));
    }

    $objects = json_decode($raw, true);
    if (!is_array($objects)) {
        return json(array("status" => "error", "message" => "Invalid PipeWire dump"));
    }

    // Find the internal stream the routing combine-stream created towards this
    // output group and move its level.  The match used to require the name to
    // be "<combine>.<target>", which module-combine-stream never produces --
    // it names them "output.<combine>_<target>" -- so nothing was ever found
    // and every routing fader reported success while doing nothing.
    $success = false;
    foreach (pw_find_combine_streams($objects, $routingNodeName, $ogNodeName) as $nid => $channels) {
        if (pw_set_node_volume_linear($nid, $volumeLinear, $channels)) {
            $success = true;
        }
    }

    // Also update saved config for persistence
    $saved = pw_update_json_file($configFile, function (&$igData) use ($igId, $ogId, $isMuteToggle, $muted, $volumePct) {
        if (!is_array($igData) || !isset($igData['inputGroups'])) {
            return false;
        }
        foreach ($igData['inputGroups'] as &$ig) {
            if (intval($ig['id']) === $igId) {
                if (!isset($ig['routing']))
                    $ig['routing'] = array();
                $pathKey = strval($ogId);
                if (!isset($ig['routing'][$pathKey]))
                    $ig['routing'][$pathKey] = array();
                if ($isMuteToggle) {
                    $ig['routing'][$pathKey]['mute'] = $muted;
                } else {
                    $ig['routing'][$pathKey]['volume'] = $volumePct;
                    $ig['routing'][$pathKey]['mute'] = false;
                }
                break;
            }
        }
        unset($ig);
        return true;
    }, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES);

    $what = $isMuteToggle
        ? ($muted ? "Route muted" : "Route unmuted at {$volumePct}%")
        : "Route volume set to {$volumePct}%";

    $answer = array(
        "status" => $success ? "OK" : "warning",
        "message" => $success ? $what : "Volume saved but real-time update may need Apply",
        "volume" => $volumePct
    );
    if (!$saved)
        return pw_not_saved_warning($configFile, $answer, $success);
    return json($answer);
}

/////////////////////////////////////////////////////////////////////////////
// GET /api/pipewire/audio/routing/presets
// List saved routing presets
function GetRoutingPresets()
{
    global $settings;
    $presetsDir = $settings['mediaDirectory'] . "/config/routing-presets";
    $presets = array();

    if (is_dir($presetsDir)) {
        $files = glob($presetsDir . "/*.json");
        foreach ($files as $file) {
            $name = basename($file, '.json');
            $data = json_decode(file_get_contents($file), true);
            $presets[] = array(
                'name' => $name,
                'description' => isset($data['description']) ? $data['description'] : '',
                'created' => date('Y-m-d H:i:s', filemtime($file))
            );
        }
    }

    return json(array('presets' => $presets));
}

/////////////////////////////////////////////////////////////////////////////
// GET /api/pipewire/audio/routing/presets/names
// Returns a simple JSON array of preset names (for command dropdowns)
function GetRoutingPresetNames()
{
    global $settings;
    $presetsDir = $settings['mediaDirectory'] . "/config/routing-presets";
    $names = array();

    if (is_dir($presetsDir)) {
        $files = glob($presetsDir . "/*.json");
        foreach ($files as $file) {
            $names[] = basename($file, '.json');
        }
    }
    sort($names);
    return json($names);
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/audio/routing/presets
// Save current routing config as a preset
// Body: { "name": "Christmas Show", "description": "..." }
function SaveRoutingPreset()
{
    global $settings;
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-input-groups.json";
    $presetsDir = $settings['mediaDirectory'] . "/config/routing-presets";

    $body = json_decode(file_get_contents('php://input'), true);
    if (!$body || !isset($body['name']) || empty(trim($body['name']))) {
        http_response_code(400);
        return json(array("status" => "error", "message" => "Missing preset name"));
    }

    $name = preg_replace('/[^a-zA-Z0-9_ -]/', '', trim($body['name']));
    if (empty($name)) {
        http_response_code(400);
        return json(array("status" => "error", "message" => "Invalid preset name"));
    }

    if (!file_exists($configFile)) {
        return json(array("status" => "error", "message" => "No input groups configured"));
    }

    // Read current config and extract routing data.  A damaged file must not
    // replace a good preset with one that has no routes.
    $data = json_decode(file_get_contents($configFile), true);
    if (!is_array($data) || !isset($data['inputGroups']) || !is_array($data['inputGroups'])) {
        http_response_code(500);
        return json(array("status" => "error", "message" => "The input groups could not be read, so the preset was not saved"));
    }

    // Create presets directory
    if (!is_dir($presetsDir)) {
        mkdir($presetsDir, 0775, true);
    }

    $preset = array(
        'name' => $name,
        'description' => isset($body['description']) ? $body['description'] : '',
        'savedAt' => date('Y-m-d H:i:s'),
        'routing' => array()
    );

    if (is_array($data) && isset($data['inputGroups'])) {
        foreach ($data['inputGroups'] as $ig) {
            $igId = isset($ig['id']) ? intval($ig['id']) : 0;
            $preset['routing'][] = array(
                'inputGroupId' => $igId,
                'inputGroupName' => isset($ig['name']) ? $ig['name'] : '',
                'outputs' => isset($ig['outputs']) ? $ig['outputs'] : array(),
                'routing' => isset($ig['routing']) ? $ig['routing'] : array(),
                'effects' => isset($ig['effects']) ? $ig['effects'] : array()
            );
        }
    }

    // Snapshot video routing (which source feeds which video output group)
    $videoGroupsFile = $settings['mediaDirectory'] . "/config/pipewire-video-groups.json";
    if (file_exists($videoGroupsFile)) {
        $vData = json_decode(file_get_contents($videoGroupsFile), true);
        if (is_array($vData) && isset($vData['videoOutputGroups'])) {
            $videoRouting = array();
            foreach ($vData['videoOutputGroups'] as $vg) {
                if (!isset($vg['enabled']) || !$vg['enabled'])
                    continue;
                $videoRouting[] = array(
                    'groupId' => intval($vg['id']),
                    'groupName' => isset($vg['name']) ? $vg['name'] : '',
                    'videoSource' => isset($vg['videoSource']) ? $vg['videoSource'] : '',
                );
            }
            if (!empty($videoRouting)) {
                $preset['videoRouting'] = $videoRouting;
            }
        }
    }

    $presetFile = $presetsDir . "/" . $name . ".json";
    if (file_put_contents($presetFile, json_encode($preset, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES)) === false) {
        http_response_code(500);
        return json(array("status" => "error", "message" => "Preset '$name' could not be written"));
    }

    GenerateBackupViaAPI("Routing preset '$name' saved.");

    return json(array("status" => "OK", "message" => "Preset '$name' saved", "name" => $name));
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/audio/routing/presets/load
// Load a routing preset and apply it to current input groups
// Body: { "name": "Christmas Show" }
function LoadRoutingPreset()
{
    global $settings;
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-input-groups.json";
    $presetsDir = $settings['mediaDirectory'] . "/config/routing-presets";

    $body = json_decode(file_get_contents('php://input'), true);
    if (!$body || !isset($body['name'])) {
        http_response_code(400);
        return json(array("status" => "error", "message" => "Missing preset name"));
    }

    $name = preg_replace('/[^a-zA-Z0-9_ -]/', '', trim($body['name']));
    $presetFile = $presetsDir . "/" . $name . ".json";

    if (!file_exists($presetFile)) {
        http_response_code(404);
        return json(array("status" => "error", "message" => "Preset '$name' not found"));
    }

    if (!file_exists($configFile)) {
        return json(array("status" => "error", "message" => "No input groups configured"));
    }

    $preset = json_decode(file_get_contents($presetFile), true);
    $data = json_decode(file_get_contents($configFile), true);

    if (!is_array($preset) || !isset($preset['routing']) || !is_array($data) || !isset($data['inputGroups'])) {
        return json(array("status" => "error", "message" => "Invalid preset or config data"));
    }

    // Apply preset routing to matching input groups (by ID)
    $applied = 0;
    pw_update_json_file($configFile, function (&$data) use ($preset, &$applied) {
        if (!is_array($data) || !isset($data['inputGroups'])) {
            return false;
        }
        foreach ($preset['routing'] as $presetIg) {
            $presetIgId = intval($presetIg['inputGroupId']);
            foreach ($data['inputGroups'] as &$ig) {
                if (intval($ig['id']) === $presetIgId) {
                    $ig['outputs'] = $presetIg['outputs'];
                    $ig['routing'] = $presetIg['routing'];
                    if (isset($presetIg['effects'])) {
                        $ig['effects'] = $presetIg['effects'];
                    }
                    $applied++;
                    break;
                }
            }
            unset($ig);
        }
        return true;
    }, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES);

    // Apply video routing from preset (if present)
    $videoApplied = 0;
    if (isset($preset['videoRouting']) && is_array($preset['videoRouting'])) {
        $videoGroupsFile = $settings['mediaDirectory'] . "/config/pipewire-video-groups.json";
        if (file_exists($videoGroupsFile)) {
            $videoApplied = pw_store_preset_video_routing($videoGroupsFile, $preset['videoRouting']);
        }
    }

    GenerateBackupViaAPI("Routing preset '$name' loaded.");

    $msg = "Preset '$name' loaded ($applied audio group(s)";
    if ($videoApplied > 0) {
        $msg .= ", $videoApplied video group(s)";
    }
    $msg .= " updated). Apply to activate.";

    return json(array(
        "status" => "OK",
        "message" => $msg,
        "applied" => $applied,
        "videoApplied" => $videoApplied,
        "needsApply" => true
    ));
}

/////////////////////////////////////////////////////////////////////////////
// DELETE /api/pipewire/audio/routing/presets/:name
// Delete a routing preset
function DeleteRoutingPreset()
{
    global $settings;
    $presetsDir = $settings['mediaDirectory'] . "/config/routing-presets";

    $name = params('name');
    if (empty($name)) {
        http_response_code(400);
        return json(array("status" => "error", "message" => "Missing preset name"));
    }

    $name = preg_replace('/[^a-zA-Z0-9_ -]/', '', trim($name));
    $presetFile = $presetsDir . "/" . $name . ".json";

    if (!file_exists($presetFile)) {
        http_response_code(404);
        return json(array("status" => "error", "message" => "Preset '$name' not found"));
    }

    unlink($presetFile);
    return json(array("status" => "OK", "message" => "Preset '$name' deleted"));
}

/////////////////////////////////////////////////////////////////////////////
// Store a routing preset's video sources into pipewire-video-groups.json.
// With $onlyChanges, groups already on their source are left alone and not
// counted.  Returns the number of groups set.
function pw_store_preset_video_routing($videoGroupsFile, $videoRouting, $onlyChanges = false)
{
    $count = 0;
    pw_update_json_file($videoGroupsFile, function (&$vData) use ($videoRouting, $onlyChanges, &$count) {
        $count = 0;
        if (!is_array($vData) || !isset($vData['videoOutputGroups']) || !is_array($vData['videoOutputGroups'])) {
            return false;
        }
        foreach ($videoRouting as $vr) {
            $gid = intval($vr['groupId']);
            foreach ($vData['videoOutputGroups'] as &$vg) {
                if (intval($vg['id']) === $gid) {
                    $newSrc = isset($vr['videoSource']) ? $vr['videoSource'] : '';
                    $curSrc = isset($vg['videoSource']) ? $vg['videoSource'] : '';
                    if (!$onlyChanges || $newSrc !== $curSrc) {
                        $vg['videoSource'] = $newSrc;
                        $count++;
                    }
                    break;
                }
            }
            unset($vg);
        }
        return !$onlyChanges || $count > 0;
    }, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES);
    return $count;
}

/////////////////////////////////////////////////////////////////////////////
// Switch the video groups to a routing preset's sources, for
// LiveApplyRoutingPreset(): stored, and written to the consumer list, which is
// what fppd reads.  Returns the number of groups that had another source.
function pw_apply_preset_video_routing($preset)
{
    global $settings;
    $videoGroupsFile = $settings['mediaDirectory'] . "/config/pipewire-video-groups.json";
    if (!isset($preset['videoRouting']) || !is_array($preset['videoRouting']) || !file_exists($videoGroupsFile))
        return 0;

    $changed = pw_store_preset_video_routing($videoGroupsFile, $preset['videoRouting'], true);
    if ($changed > 0)
        ApplyPipeWireVideoGroups();
    return $changed;
}

/////////////////////////////////////////////////////////////////////////////
// Store a routing preset's outputs, routing and effects into the input groups
// it names, for LiveApplyRoutingPreset().  Re-read rather than its own copy:
// the live apply spends seconds in pw-cli between reading and saving.
function pw_store_routing_preset($configFile, $preset)
{
    pw_update_json_file($configFile, function (&$data) use ($preset) {
        if (!is_array($data) || !isset($data['inputGroups'])) {
            return false;
        }
        foreach ($preset['routing'] as $presetIg) {
            $presetIgId = intval($presetIg['inputGroupId']);
            foreach ($data['inputGroups'] as &$ig) {
                if (intval($ig['id']) === $presetIgId) {
                    $ig['outputs'] = $presetIg['outputs'];
                    $ig['routing'] = isset($presetIg['routing']) ? $presetIg['routing'] : array();
                    if (isset($presetIg['effects'])) {
                        $ig['effects'] = $presetIg['effects'];
                    }
                    break;
                }
            }
            unset($ig);
        }
        return true;
    }, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES);
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/audio/routing/presets/live-apply
// Load a routing preset and apply it live, or with a restart of PipeWire if it has to.
//
// Live-applied changes (no PipeWire restart):
//   - Routing path volume / mute changes
//   - EQ band parameter changes (freq, gain, Q)
//
// Changes that require a PipeWire restart (topology changes):
//   - Adding / removing output group targets
//   - Enabling / disabling EQ
//   - Changing number of EQ bands, or a band's type
//   - Unmuting a path that was muted at the last apply: it has no stream
//
// Body: { "name": "Christmas Show" }
function LiveApplyRoutingPreset()
{
    global $settings, $SUDO;
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-input-groups.json";
    $presetsDir = $settings['mediaDirectory'] . "/config/routing-presets";
    $outputGroupsFile = $settings['mediaDirectory'] . "/config/pipewire-audio-groups.json";

    $body = json_decode(file_get_contents('php://input'), true);
    if (!$body || !isset($body['name'])) {
        http_response_code(400);
        return json(array("status" => "error", "message" => "Missing preset name"));
    }

    $name = preg_replace('/[^a-zA-Z0-9_ -]/', '', trim($body['name']));
    $presetFile = $presetsDir . "/" . $name . ".json";

    if (!file_exists($presetFile)) {
        http_response_code(404);
        return json(array("status" => "error", "message" => "Preset '$name' not found"));
    }

    if (!file_exists($configFile)) {
        return json(array("status" => "error", "message" => "No input groups configured"));
    }

    $preset = json_decode(file_get_contents($presetFile), true);
    $data = json_decode(file_get_contents($configFile), true);

    if (
        !is_array($preset) || !isset($preset['routing']) ||
        !is_array($data) || !isset($data['inputGroups'])
    ) {
        return json(array("status" => "error", "message" => "Invalid preset or config data"));
    }

    // Load output groups for node name resolution
    $outputGroups = array();
    if (file_exists($outputGroupsFile)) {
        $ogData = json_decode(file_get_contents($outputGroupsFile), true);
        if (is_array($ogData) && isset($ogData['groups'])) {
            $outputGroups = $ogData['groups'];
        }
    }

    // As the generators do, so that the node names below are the running ones:
    // a group saved by an older FPP can have a quote or backslash in its name.
    $data = PwConfSanitize($data);
    $outputGroups = PwConfSanitize($outputGroups);

    // Build output group lookup: id → node name
    $ogNodeNames = array();
    $ogEnabled = array();
    foreach ($outputGroups as $og) {
        $ogId = intval($og['id']);
        $ogName = isset($og['name']) ? $og['name'] : 'Group';
        $ogNodeNames[$ogId] = "fpp_group_" . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($ogName));
        $ogEnabled[$ogId] = !empty($og['enabled']);
    }

    // Get PipeWire dump once for all lookups
    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp";
    $raw = shell_exec($SUDO . " " . $env . " pw-dump 2>/dev/null");
    $pwObjects = !empty($raw) ? json_decode($raw, true) : null;
    if (!is_array($pwObjects)) {
        $pwObjects = array();
    }
    $runningNodes = array();
    foreach ($pwObjects as $obj) {
        if (isset($obj['info']['props']['node.name']))
            $runningNodes[$obj['info']['props']['node.name']] = true;
    }

    $topologyChanged = false;
    $volumeChanges = 0;
    $eqChanges = 0;
    $applied = 0;
    $channelLabels = array("l", "r", "c", "lfe", "rl", "rr", "sl", "sr");

    // ── Detect topology changes and apply live changes ──────────────────
    foreach ($preset['routing'] as $presetIg) {
        $presetIgId = intval($presetIg['inputGroupId']);

        // Find matching current input group
        $currentIg = null;
        foreach ($data['inputGroups'] as $ig) {
            if (intval($ig['id']) === $presetIgId) {
                $currentIg = $ig;
                break;
            }
        }
        if ($currentIg === null)
            continue;

        $igId = $presetIgId;
        $igName = isset($currentIg['name']) ? $currentIg['name'] : '';

        // ── Check: output group topology changed? ──
        $currentOutputs = isset($currentIg['outputs']) ? $currentIg['outputs'] : array();
        $presetOutputs = isset($presetIg['outputs']) ? $presetIg['outputs'] : array();
        $curSorted = $currentOutputs;
        sort($curSorted);
        $preSorted = $presetOutputs;
        sort($preSorted);
        if ($curSorted !== $preSorted) {
            $topologyChanged = true;
        }

        // ── Check: EQ topology changed (enabled/disabled, band count)? ──
        $currentEq = isset($currentIg['effects']['eq']) ? $currentIg['effects']['eq'] : array();
        $presetEq = isset($presetIg['effects']['eq']) ? $presetIg['effects']['eq'] : array();
        $curEqOn = !empty($currentEq['enabled']) && !empty($currentEq['bands']);
        $preEqOn = !empty($presetEq['enabled']) && !empty($presetEq['bands']);

        if ($curEqOn !== $preEqOn) {
            $topologyChanged = true;
        } elseif ($curEqOn && $preEqOn) {
            // The generator's names for the types: anything it doesn't know is peaking
            $types = function ($eq) {
                return array_map(function ($band) {
                    $type = isset($band['type']) ? $band['type'] : '';
                    return in_array($type, PW_EQ_BAND_TYPES, true) ? $type : 'bq_peaking';
                }, array_values($eq['bands']));
            };
            if ($types($currentEq) !== $types($presetEq)) {
                $topologyChanged = true;
            }
        }

        // ── Check: a path the preset turns on that has no stream? ──
        // One that was muted at the last apply was left out of the graph.  Only
        // where an apply makes one, or each preset would restart PipeWire.
        if (!empty($currentIg['enabled']) && !empty($currentIg['members'])) {
            foreach ($presetOutputs as $ogId) {
                $ogId = intval($ogId);
                if (
                    !empty($presetIg['routing'][strval($ogId)]['mute']) || empty($ogEnabled[$ogId])
                    || !isset($runningNodes[$ogNodeNames[$ogId]])
                )
                    continue;
                if (!pw_find_combine_streams($pwObjects, InputGroupRoutingNodeName($currentIg), $ogNodeNames[$ogId])) {
                    $topologyChanged = true;
                }
            }
        }

        $applied++;
    }

    // ── If no topology change, apply everything live ────────────────────
    if (!$topologyChanged) {
        foreach ($preset['routing'] as $presetIg) {
            $presetIgId = intval($presetIg['inputGroupId']);
            $currentIg = null;
            foreach ($data['inputGroups'] as $ig) {
                if (intval($ig['id']) === $presetIgId) {
                    $currentIg = $ig;
                    break;
                }
            }
            if ($currentIg === null)
                continue;

            $igId = $presetIgId;
            $igName = isset($currentIg['name']) ? $currentIg['name'] : '';

            $curEqOn = !empty($currentIg['effects']['eq']['enabled'])
                && !empty($currentIg['effects']['eq']['bands']);

            // Determine routing combine-stream name (with or without EQ)
            $routingNodeName = $curEqOn
                ? "fpp_route_ig_$igId"
                : "fpp_input_" . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($igName));

            // ── Live-apply routing path volumes ──
            $presetOutputs = isset($presetIg['outputs']) ? $presetIg['outputs'] : array();
            $presetRouting = isset($presetIg['routing']) ? $presetIg['routing'] : array();

            foreach ($presetOutputs as $ogId) {
                $ogId = intval($ogId);
                if (!isset($ogNodeNames[$ogId]))
                    continue;

                $ogTarget = $ogNodeNames[$ogId];
                $pathKey = strval($ogId);
                $volumePct = 100;
                $mute = false;

                if (isset($presetRouting[$pathKey])) {
                    $volumePct = isset($presetRouting[$pathKey]['volume'])
                        ? intval($presetRouting[$pathKey]['volume']) : 100;
                    $mute = !empty($presetRouting[$pathKey]['mute']);
                }

                $volumeLinear = $mute ? 0.0 : round($volumePct / 100.0, 3);

                // Find the combine-stream output member targeting this OG.
                // Shared with SetRoutingPathVolume() so a preset and a fader
                // move the same node the same way.
                foreach (pw_find_combine_streams($pwObjects, $routingNodeName, $ogTarget) as $nid => $channels) {
                    if (pw_set_node_volume_linear($nid, $volumeLinear, $channels)) {
                        $volumeChanges++;
                    }
                }
            }

            // ── Live-apply EQ band parameters ──
            $presetEq = isset($presetIg['effects']['eq'])
                ? $presetIg['effects']['eq'] : array();
            $preEqOn = !empty($presetEq['enabled'])
                && !empty($presetEq['bands']);

            if ($curEqOn && $preEqOn) {
                $fxNodeName = "fpp_fx_ig_" . $igId;
                $fxNodeId = null;

                foreach ($pwObjects as $obj) {
                    if (
                        !isset($obj['type']) ||
                        $obj['type'] !== 'PipeWire:Interface:Node'
                    )
                        continue;
                    $props = isset($obj['info']['props']) ? $obj['info']['props'] : array();
                    $nm = isset($props['node.name']) ? $props['node.name'] : '';
                    if ($nm === $fxNodeName) {
                        $fxNodeId = $obj['id'];
                        break;
                    }
                }

                if ($fxNodeId !== null) {
                    $igChannels = isset($currentIg['channels'])
                        ? intval($currentIg['channels']) : 2;
                    $numCh = min($igChannels, count($channelLabels));

                    $controls = array();
                    foreach ($presetEq['bands'] as $bi => $band) {
                        for ($ch = 0; $ch < $numCh; $ch++) {
                            $p = "eq_{$channelLabels[$ch]}_{$bi}";
                            $controls["$p:Freq"] = isset($band['freq']) ? $band['freq'] : 1000;
                            $controls["$p:Gain"] = isset($band['gain']) ? $band['gain'] : 0;
                            $controls["$p:Q"] = isset($band['q']) ? $band['q'] : 1.0;
                        }
                    }
                    if (pw_set_filter_controls($fxNodeId, $controls)) {
                        $eqChanges += count($presetEq['bands']);
                    }
                }
            }

        }

        // Persist config
        pw_store_routing_preset($configFile, $preset);

        // Video changes always need a consumer restart, so they are saved and
        // applied separately
        $vChanged = pw_apply_preset_video_routing($preset);
        $videoMsg = $vChanged > 0 ? ", $vChanged video source change(s) applied" : '';

        return json(array(
            "status" => "OK",
            "message" => "Preset '$name' live-applied ($applied groups,"
                . " $volumeChanges volume changes, $eqChanges EQ updates$videoMsg)",
            "preset" => $name,
            "applied" => $applied,
            "volumeChanges" => $volumeChanges,
            "eqChanges" => $eqChanges,
            "liveApplied" => true,
            "restarted" => false,
        ));
    }

    // ── Topology changed — must update config and do full apply ─────────
    // First update the config with the preset data
    pw_store_routing_preset($configFile, $preset);

    // Before the restart below, so that the restarted fppd reads the new sources
    pw_apply_preset_video_routing($preset);

    // Delegate to the full apply mechanism (handles PipeWire restart +
    // playback stop/resume internally)
    return ApplyPipeWireInputGroups();
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/audio/input-groups/effects
// Save input group effects config (EQ)
// Body: { "groupId": 1, "effects": { "eq": { "enabled": true, "bands": [...] } } }
function SaveInputGroupEffects()
{
    global $settings;
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-input-groups.json";

    $body = json_decode(file_get_contents('php://input'), true);
    if (!$body || !isset($body['groupId']) || !isset($body['effects'])) {
        http_response_code(400);
        return json(array("status" => "error", "message" => "Missing groupId or effects"));
    }

    if (!file_exists($configFile)) {
        return json(array("status" => "error", "message" => "No input groups configured"));
    }

    $data = json_decode(file_get_contents($configFile), true);
    $groupId = intval($body['groupId']);
    $found = false;

    foreach ($data['inputGroups'] as &$ig) {
        if (intval($ig['id']) === $groupId) {
            $ig['effects'] = $body['effects'];
            $found = true;
            break;
        }
    }
    unset($ig);

    if (!$found) {
        return json(array("status" => "error", "message" => "Input group $groupId not found"));
    }

    $effects = $body['effects'];
    $saved = pw_update_json_file($configFile, function (&$data) use ($groupId, $effects) {
        if (!is_array($data) || !isset($data['inputGroups']) || !is_array($data['inputGroups'])) {
            return false;
        }
        foreach ($data['inputGroups'] as &$ig) {
            if (intval($ig['id']) === $groupId) {
                $ig['effects'] = $effects;
                return true;
            }
        }
        return false;
    }, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES);
    if (!$saved)
        return pw_not_saved_response($configFile);
    GenerateBackupViaAPI("Input group effects updated.");

    return json(array("status" => "OK", "message" => "Effects saved. Apply to activate.", "needsApply" => true));
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/audio/input-groups/eq/update
// Real-time EQ adjustment on input group filter-chain
// Body: { "groupId": 1, "band": 0, "freq": 1000, "gain": 3, "q": 1.4 }
function UpdateInputGroupEQRealtime()
{
    global $SUDO, $settings;

    $body = json_decode(file_get_contents('php://input'), true);
    if (!$body || !isset($body['groupId']) || !isset($body['band'])) {
        return json(array("status" => "error", "message" => "Missing groupId or band"));
    }

    $groupId = intval($body['groupId']);
    $bandIdx = intval($body['band']);
    $fxNodeName = "fpp_fx_ig_" . $groupId;

    // Find the filter-chain node ID
    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp";
    $raw = shell_exec($SUDO . " " . $env . " pw-dump 2>/dev/null");
    if (empty($raw)) {
        return json(array("status" => "error", "message" => "Cannot connect to PipeWire"));
    }

    $objects = json_decode($raw, true);
    $nodeId = null;
    if (is_array($objects)) {
        foreach ($objects as $obj) {
            if (!isset($obj['type']) || $obj['type'] !== 'PipeWire:Interface:Node')
                continue;
            $props = isset($obj['info']['props']) ? $obj['info']['props'] : array();
            $nm = isset($props['node.name']) ? $props['node.name'] : '';
            if ($nm === $fxNodeName) {
                $nodeId = $obj['id'];
                break;
            }
        }
    }

    if ($nodeId === null) {
        return json(array("status" => "error", "message" => "Filter-chain node '$fxNodeName' not found. Apply input groups first."));
    }

    // Load input group config to get channel count
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-input-groups.json";
    $igChannels = 2;
    if (file_exists($configFile)) {
        $data = json_decode(file_get_contents($configFile), true);
        if (is_array($data) && isset($data['inputGroups'])) {
            foreach ($data['inputGroups'] as $ig) {
                if (intval($ig['id']) === $groupId) {
                    $igChannels = isset($ig['channels']) ? intval($ig['channels']) : 2;
                    break;
                }
            }
        }
    }

    // Set EQ params on all channels for this band
    $channelLabels = array("l", "r", "c", "lfe", "rl", "rr", "sl", "sr");
    $numCh = min($igChannels, count($channelLabels));
    $controls = array();
    for ($ch = 0; $ch < $numCh; $ch++) {
        $p = "eq_{$channelLabels[$ch]}_{$bandIdx}";
        foreach (array('freq' => 'Freq', 'gain' => 'Gain', 'q' => 'Q') as $key => $control) {
            if (isset($body[$key]))
                $controls["$p:$control"] = $body[$key];
        }
    }
    $success = pw_set_filter_controls($nodeId, $controls);

    // Also save to config for persistence
    if (file_exists($configFile)) {
        pw_update_json_file($configFile, function (&$data) use ($groupId, $bandIdx, $body) {
            if (!is_array($data) || !isset($data['inputGroups']) || !is_array($data['inputGroups'])) {
                return false;
            }
            foreach ($data['inputGroups'] as &$ig) {
                if (intval($ig['id']) === $groupId) {
                    if (isset($ig['effects']['eq']['bands'][$bandIdx])) {
                        if (isset($body['freq']))
                            $ig['effects']['eq']['bands'][$bandIdx]['freq'] = floatval($body['freq']);
                        if (isset($body['gain']))
                            $ig['effects']['eq']['bands'][$bandIdx]['gain'] = floatval($body['gain']);
                        if (isset($body['q']))
                            $ig['effects']['eq']['bands'][$bandIdx]['q'] = floatval($body['q']);
                    }
                    break;
                }
            }
            unset($ig);
            return true;
        }, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES);
    }

    return json(array(
        "status" => $success ? "OK" : "error",
        "message" => $success ? "EQ band $bandIdx updated" : "Some EQ params failed to update"
    ));
}

/////////////////////////////////////////////////////////////////////////////
// GET /api/pipewire/audio/sources
// Returns available PipeWire audio capture sources (ALSA Audio/Source nodes)
function GetPipeWireAudioSources()
{
    global $SUDO;

    $sources = array();
    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp";
    $raw = shell_exec($SUDO . " " . $env . " pw-dump 2>/dev/null");
    if (empty($raw)) {
        return json($sources);
    }

    $objects = json_decode($raw, true);
    if (!is_array($objects)) {
        return json($sources);
    }

    foreach ($objects as $obj) {
        $type = isset($obj['type']) ? $obj['type'] : '';
        if ($type !== 'PipeWire:Interface:Node')
            continue;

        $props = isset($obj['info']['props']) ? $obj['info']['props'] : array();
        $mc = isset($props['media.class']) ? $props['media.class'] : '';

        // Only include Audio/Source (capture devices)
        if ($mc !== 'Audio/Source')
            continue;

        $name = isset($props['node.name']) ? $props['node.name'] : '';
        $desc = isset($props['node.description']) ? $props['node.description'] : $name;
        $nick = isset($props['node.nick']) ? $props['node.nick'] : '';

        // Skip PipeWire internal monitors and virtual sources
        if (strpos($name, '.monitor') !== false)
            continue;

        // Get card ID from alsa properties
        $cardId = '';
        if (isset($props['alsa.card'])) {
            // Resolve to stable ID via /proc/asound
            $cardNum = intval($props['alsa.card']);
            $idFile = @file_get_contents("/proc/asound/card$cardNum/id");
            if ($idFile !== false) {
                $cardId = trim($idFile);
            }
        }

        $channels = isset($props['audio.channels']) ? intval($props['audio.channels']) : 2;
        $rate = isset($props['audio.rate']) ? intval($props['audio.rate']) : 48000;

        $sources[] = array(
            'nodeId' => $obj['id'],
            'name' => $name,
            'description' => $desc,
            'nick' => $nick,
            'cardId' => $cardId,
            'channels' => $channels,
            'sampleRate' => $rate,
            'mediaClass' => $mc,
            'state' => isset($obj['info']['state']) ? $obj['info']['state'] : '',
        );
    }

    return json($sources);
}

/**
 * List PipeWire Audio/Source nodes registered by plugins with fppd's
 * AudioSourceRegistry (via AudioSourceRegistry::INSTANCE.registerSource()).
 * Passthrough to fppd's HTTP server; returns an empty list when fppd is
 * not running. The registry is in-fppd-memory only -- saved input-group
 * members store the nodeName themselves, so nothing needs to persist here.
 *
 * @route GET /api/pipewire/audio/plugin-sources
 * @response 200 Object with a `sources` array.
 */
function GetPipeWirePluginSources()
{
    $result = array("sources" => array());

    $ch = curl_init("http://127.0.0.1:32322/pipewire/audio/plugin-sources");
    curl_setopt($ch, CURLOPT_RETURNTRANSFER, true);
    curl_setopt($ch, CURLOPT_CONNECTTIMEOUT, 1);
    curl_setopt($ch, CURLOPT_TIMEOUT, 3);
    $raw = curl_exec($ch);
    curl_close($ch);

    if ($raw !== false) {
        $data = json_decode($raw, true);
        if (is_array($data) && isset($data['sources']) && is_array($data['sources'])) {
            $result['sources'] = $data['sources'];
        }
    }

    return json($result);
}

/////////////////////////////////////////////////////////////////////////////
// Helper: PipeWire channel position array for a channel count.
// Same table the input-mixing UI uses, so a mapping synthesised here and one
// picked by hand in the UI describe the same layout.
function PipeWireChannelPositions($channels)
{
    static $positions = array(
        1 => array("MONO"),
        2 => array("FL", "FR"),
        3 => array("FL", "FR", "FC"),
        4 => array("FL", "FR", "RL", "RR"),
        5 => array("FL", "FR", "FC", "RL", "RR"),
        6 => array("FL", "FR", "FC", "LFE", "RL", "RR"),
        7 => array("FL", "FR", "FC", "LFE", "RL", "RR", "RC"),
        8 => array("FL", "FR", "FC", "LFE", "RL", "RR", "SL", "SR")
    );
    $channels = intval($channels);
    return isset($positions[$channels]) ? $positions[$channels] : $positions[2];
}

/////////////////////////////////////////////////////////////////////////////
// Helper: Channel count and channel positions of a PipeWire node, by
// node.name: array('channels' => int, 'positions' => array of names).
// Neither is known (0, array()) when the node is not in the graph -- which is
// normal for nodes fppd publishes, because PipeWire is started before fppd.
// pw-dump is cached for the life of the request: config generation asks about
// several nodes and the graph cannot change underneath a single generation.
function ResolvePipeWireNodeAudio($nodeName)
{
    global $SUDO;
    static $audioByNode = null;

    $unknown = array('channels' => 0, 'positions' => array());
    if (empty($nodeName)) {
        return $unknown;
    }

    if ($audioByNode === null) {
        $audioByNode = array();
        $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp";
        $raw = shell_exec($SUDO . " " . $env . " pw-dump 2>/dev/null");
        $objects = $raw ? json_decode($raw, true) : null;
        if (is_array($objects)) {
            foreach ($objects as $obj) {
                $props = isset($obj['info']['props']) ? $obj['info']['props'] : null;
                if (!$props || !isset($props['node.name'])) {
                    continue;
                }
                $format = isset($obj['info']['params']['Format'][0]) ? $obj['info']['params']['Format'][0] : array();
                $ch = 0;
                if (isset($props['audio.channels'])) {
                    $ch = intval($props['audio.channels']);
                } elseif (isset($format['channels'])) {
                    $ch = intval($format['channels']);
                }
                // audio.position is "FL,FR" from the ALSA monitor and
                // "[ FL FR ]" from a config file; the negotiated Format has
                // an array.
                $pos = array();
                if (isset($props['audio.position']) && is_string($props['audio.position'])) {
                    $pos = preg_split('/[\s,\[\]]+/', $props['audio.position'], -1, PREG_SPLIT_NO_EMPTY);
                } elseif (isset($format['position']) && is_array($format['position'])) {
                    $pos = $format['position'];
                }
                $pos = array_values(array_filter($pos, function ($p) {
                    return is_string($p) && preg_match('/^[A-Z][A-Z0-9]*$/', $p);
                }));
                if ($ch <= 0) {
                    $ch = count($pos);
                }
                if ($ch > 0) {
                    // Positions only when there is one per channel.
                    $audioByNode[$props['node.name']] = array('channels' => $ch,
                        'positions' => count($pos) === $ch ? $pos : array());
                }
            }
        }
    }

    return isset($audioByNode[$nodeName]) ? $audioByNode[$nodeName] : $unknown;
}

// Helper: Channel count of a PipeWire node, by node.name (see
// ResolvePipeWireNodeAudio()).  Callers must treat 0 as "unknown", not as "no
// channels".
function ResolvePipeWireNodeChannels($nodeName)
{
    $audio = ResolvePipeWireNodeAudio($nodeName);
    return $audio['channels'];
}

/////////////////////////////////////////////////////////////////////////////
// Helper: Resolve ALSA card ID to exact PipeWire capture node name
// Queries pw-dump to find the Audio/Source node matching the given card ID.
function ResolveAlsaCaptureNodeName($cardId)
{
    global $SUDO;

    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp";
    $raw = shell_exec($SUDO . " " . $env . " pw-dump 2>/dev/null");
    if (empty($raw))
        return '';

    $objects = json_decode($raw, true);
    if (!is_array($objects))
        return '';

    foreach ($objects as $obj) {
        $type = isset($obj['type']) ? $obj['type'] : '';
        if ($type !== 'PipeWire:Interface:Node')
            continue;

        $props = isset($obj['info']['props']) ? $obj['info']['props'] : array();
        $mc = isset($props['media.class']) ? $props['media.class'] : '';
        if ($mc !== 'Audio/Source')
            continue;

        $name = isset($props['node.name']) ? $props['node.name'] : '';
        if (empty($name) || strpos($name, 'alsa_input') !== 0)
            continue;

        // Match by ALSA card ID
        if (isset($props['alsa.card'])) {
            $cardNum = intval($props['alsa.card']);
            $idFile = @file_get_contents("/proc/asound/card$cardNum/id");
            if ($idFile !== false && trim($idFile) === $cardId) {
                return $name;
            }
        }
    }

    return '';
}

/////////////////////////////////////////////////////////////////////////////
// Helper: Generate PipeWire input group config (combine-stream + loopback)
/**
 * Make saved audio config safe to splice into a PipeWire .conf drop-in.
 *
 * The generators below write user-entered values (group, card and stream
 * names) into SPA-JSON quoted strings and "# ..." comments.  Those files are
 * loaded by a root PipeWire daemon that honours context.exec, so a quote,
 * backslash or line break in a value could close the string or the comment and
 * add sections of its own.  Removing those characters from every string (and
 * key) in the config, once, at the top of each generator, keeps every quoted
 * and comment context closed - including configs saved before this existed.
 * Values written UNQUOTED (bare tokens) need more than this; they go through
 * PwConfToken() or an allowlist where they are used.
 */
function PwConfSanitize($data)
{
    if (is_string($data)) {
        return preg_replace('/[\x00-\x1f\x7f"\\\\]/', '', $data);
    }
    if (!is_array($data)) {
        return $data;
    }
    $out = array();
    foreach ($data as $k => $v) {
        $out[is_string($k) ? PwConfSanitize($k) : $k] = PwConfSanitize($v);
    }
    return $out;
}

/**
 * A value written as a bare (unquoted) SPA-JSON token: whitespace, '=', ':',
 * braces or brackets would end it and start new keys.  Returns $default for
 * anything that is not a plain word.
 */
function PwConfToken($v, $default)
{
    $v = trim(strval($v));
    return preg_match('/^[A-Za-z0-9_.-]+$/', $v) ? $v : $default;
}

// filter-chain builtin biquad labels the EQ editor offers.
const PW_EQ_BAND_TYPES = array('bq_peaking', 'bq_lowshelf', 'bq_highshelf', 'bq_lowpass',
    'bq_highpass', 'bq_notch', 'bq_bandpass', 'bq_allpass');

function GeneratePipeWireInputGroupsConfig($inputGroups, $outputGroups)
{
    global $settings;
    $inputGroups = PwConfSanitize($inputGroups);
    $outputGroups = PwConfSanitize($outputGroups);
    $channelPositions = array(
        1 => "[ MONO ]",
        2 => "[ FL FR ]",
        3 => "[ FL FR FC ]",
        4 => "[ FL FR RL RR ]",
        5 => "[ FL FR FC RL RR ]",
        6 => "[ FL FR FC LFE RL RR ]",
        7 => "[ FL FR FC LFE RL RR RC ]",
        8 => "[ FL FR FC LFE RL RR SL SR ]"
    );

    $conf = "# Auto-generated by FPP - PipeWire Input Groups (Mix Buses)\n";
    $conf .= "# Do not edit manually - managed via FPP UI\n";
    $conf .= "# Loaded before 97-fpp-audio-groups.conf so input group nodes\n";
    $conf .= "# exist when output groups are created.\n\n";

    // ── Pre-pass: determine which fppd stream slots need a tee (fan-out
    //    to multiple input groups).  When a stream appears in only one
    //    enabled group, fppd's pipewiresink connects directly to that
    //    group's combine-stream.  When it appears in 2+ groups, we create
    //    an intermediate null-audio-sink ("tee") that fppd targets, then
    //    use monitor-capture loopbacks from the tee into each group.
    $streamGroupCount = array(); // sourceId => count of enabled groups
    $streamPrimaryGroup = array(); // sourceId => igNodeName (first-wins, used when count==1)
    foreach ($inputGroups as $ig) {
        if (!isset($ig['enabled']) || !$ig['enabled'])
            continue;
        if (!isset($ig['members']) || empty($ig['members']))
            continue;
        foreach ($ig['members'] as $mbr) {
            if (isset($mbr['type']) && $mbr['type'] === 'fppd_stream') {
                $sourceId = isset($mbr['sourceId']) ? $mbr['sourceId'] : 'fppd_stream_1';
                if (!isset($streamGroupCount[$sourceId])) {
                    $streamGroupCount[$sourceId] = 0;
                    $igName = isset($ig['name']) ? $ig['name'] : 'Input Group';
                    $streamPrimaryGroup[$sourceId] = "fpp_input_" . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($igName));
                }
                $streamGroupCount[$sourceId]++;
            }
        }
    }
    $streamNeedsTee = array();
    foreach ($streamGroupCount as $sid => $cnt) {
        if ($cnt > 1) {
            $streamNeedsTee[$sid] = true;
        }
    }

    // ── Null-audio-sink tee nodes for fan-out streams ──
    if (!empty($streamNeedsTee)) {
        $conf .= "context.objects = [\n";
        foreach ($streamNeedsTee as $sourceId => $unused) {
            $teeName = "fpp_tee_" . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($sourceId));
            $slotNum = 1;
            if (preg_match('/fppd_stream_(\d+)/', $sourceId, $m)) {
                $slotNum = intval($m[1]);
            }
            $conf .= "  # Tee (null-sink) for $sourceId fan-out\n";
            $conf .= "  { factory = adapter\n";
            $conf .= "    args = {\n";
            $conf .= "      factory.name = support.null-audio-sink\n";
            $conf .= "      node.name = \"$teeName\"\n";
            $conf .= "      node.description = \"FPP Media Stream $slotNum Tee\"\n";
            $conf .= "      media.class = Audio/Sink\n";
            $conf .= "      audio.position = [ FL FR ]\n";
            $conf .= "      monitor.channel-volumes = true\n";
            $conf .= "      monitor.passthrough = true\n";
            $conf .= "    }\n";
            $conf .= "    " . PW_NOFAIL_FLAG . "\n";
            $conf .= "  }\n";
        }
        $conf .= "]\n\n";
    }

    $conf .= "context.modules = [\n";

    foreach ($inputGroups as $ig) {
        if (!isset($ig['enabled']) || !$ig['enabled'])
            continue;
        if (!isset($ig['members']) || empty($ig['members']))
            continue;

        $groupId = isset($ig['id']) ? intval($ig['id']) : 0;
        $groupName = isset($ig['name']) ? $ig['name'] : "Input Group";
        $nodeName = "fpp_input_" . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($groupName));
        $groupChannels = isset($ig['channels']) ? intval($ig['channels']) : 2;
        $groupPos = isset($channelPositions[$groupChannels]) ? $channelPositions[$groupChannels] : "[ FL FR ]";

        // ── Combine-stream sink for this input group (mix bus) ──
        //
        // How this works:
        //   - combine.mode=sink creates a virtual sink that MIXES all incoming
        //     streams (fppd, loopback captures, etc. all target this sink)
        //   - stream.rules match OUTPUT TARGETS: Audio/Sink nodes where the
        //     mixed audio gets sent TO.  These are the output group sinks.
        //   - Sources (fppd, loopbacks) connect INTO the sink via target-object.
        //     They do NOT need stream.rules entries.
        //
        // Resolve which output groups this input group routes to:
        $outputs = isset($ig['outputs']) ? $ig['outputs'] : array();
        $routing = isset($ig['routing']) ? $ig['routing'] : array();
        $outputRules = array();
        foreach ($outputs as $outGroupId) {
            // Check per-path routing settings
            $pathKey = strval($outGroupId);
            $pathVolume = 100;
            $pathMute = false;
            if (isset($routing[$pathKey])) {
                $pathVolume = isset($routing[$pathKey]['volume']) ? intval($routing[$pathKey]['volume']) : 100;
                $pathMute = isset($routing[$pathKey]['mute']) && $routing[$pathKey]['mute'];
            }
            // Skip muted paths
            if ($pathMute)
                continue;

            foreach ($outputGroups as $og) {
                if (isset($og['id']) && intval($og['id']) === intval($outGroupId)) {
                    if (!isset($og['enabled']) || !$og['enabled'])
                        continue;
                    $ogName = isset($og['name']) ? $og['name'] : 'Group';
                    $outNodeName = "fpp_group_" . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($ogName));
                    $outputRules[] = array(
                        'name' => $outNodeName,
                        'desc' => $ogName,
                        'volume' => $pathVolume,
                        'ogId' => intval($outGroupId),
                        'channels' => isset($og['channels']) ? intval($og['channels']) : 2
                    );
                    break;
                }
            }
        }

        if (empty($outputRules)) {
            $conf .= "  # Input Group: $groupName (SKIPPED — no output groups routed)\n";
            continue;
        }

        // Check if input group has effects (EQ) enabled
        $hasEffects = isset($ig['effects']['eq']['enabled']) && $ig['effects']['eq']['enabled']
            && isset($ig['effects']['eq']['bands']) && !empty($ig['effects']['eq']['bands']);

        $channelLabels = array("l", "r", "c", "lfe", "rl", "rr", "sl", "sr");
        $numCh = min($groupChannels, count($channelLabels));

        // Helper: generate stream.rules block for output groups with per-path volume
        //
        // Channel layout, both ends (issue #2620 is the same bug on the output
        // group side):
        //   - combine.audio.position names channels of THIS input group's
        //     combine sink -- the source of the stream.  It may only contain
        //     labels that sink actually has, i.e. the input group's layout.
        //   - audio.position is the layout the created stream presents to the
        //     output group's sink.
        // Emitting the OUTPUT group's layout for both breaks every path where
        // the two channel counts differ: a stereo mix bus feeding an 8ch group
        // asks combine-stream for FC/LFE/RL/RR/SL/SR that the 2ch combine does
        // not have, and the stream then carries silence on every channel --
        // links go active, volumes read 1.0, and nothing is audible.
        // So map the positions the two layouts share, in output order, and let
        // the output channels with no counterpart stay silent.  Layouts are not
        // prefixes of each other (4ch is FL FR RL RR, not the first four of
        // 8ch), so this has to be a positional intersection, not a truncation.
        $generateOutputRules = function ($rules) use (&$conf, $groupChannels) {
            $inPosList = PipeWireChannelPositions($groupChannels);
            $conf .= "      stream.rules = [\n";
            foreach ($rules as $rule) {
                $volLinear = round($rule['volume'] / 100.0, 3);
                $outCh = isset($rule['channels']) ? intval($rule['channels']) : 2;
                $outPosList = PipeWireChannelPositions($outCh);
                // array_intersect keeps the first array's order, so the shared
                // channels come out in the output group's order.
                $common = array_values(array_intersect($outPosList, $inPosList));
                $remixLine = '';
                if (!empty($common)) {
                    $posStr = "[ " . implode(" ", $common) . " ]";
                    $combinePos = $posStr;
                    $streamPos = $posStr;
                } else {
                    // No shared labels at all -- MONO on exactly one side, which
                    // shares no position name with any multichannel layout.
                    // Direct mapping is impossible, so hand channelmix the input
                    // group's own layout and let it fold or spread to the
                    // target.  dont-remix has to come off for that to happen;
                    // create-stream props override the stream.props default.
                    $posStr = "[ " . implode(" ", $inPosList) . " ]";
                    $combinePos = $posStr;
                    $streamPos = $posStr;
                    $remixLine = "              stream.dont-remix = false\n";
                }
                $conf .= "        { matches = [\n";
                $conf .= "            { media.class = \"Audio/Sink\"\n";
                $conf .= "              node.name = \"" . $rule['name'] . "\"\n";
                $conf .= "            }\n";
                $conf .= "          ]\n";
                $conf .= "          actions = {\n";
                $conf .= "            create-stream = {\n";
                $conf .= "              node.target = \"" . $rule['name'] . "\"\n";
                $conf .= "              combine.audio.position = $combinePos\n";
                $conf .= "              audio.position = $streamPos\n";
                $conf .= $remixLine;
                if ($volLinear < 0.999) {
                    $conf .= "              channelmix.volume = $volLinear\n";
                }
                $conf .= "            }\n";
                $conf .= "          }\n";
                $conf .= "        }\n";
            }
            $conf .= "      ]\n";
        };

        if ($hasEffects) {
            // ── Architecture with effects ──
            // Input sources → combine-stream(input group) → filter-chain(EQ) → routing combine-stream → output groups
            $fxNodeName = "fpp_fx_ig_" . $groupId;
            $fxOutName = $fxNodeName . "_out";
            $routeNodeName = "fpp_route_ig_" . $groupId;

            // 1. Filter-chain for EQ processing
            $bands = array_values((array) $ig['effects']['eq']['bands']); // links assume indices 0..n-1
            $fxDesc = "EQ: $groupName";

            $conf .= "  # Input Group EQ: $groupName\n";
            $conf .= "  { name = libpipewire-module-filter-chain\n";
            $conf .= "    args = {\n";
            $conf .= "      node.description = \"$fxDesc\"\n";
            $conf .= "      filter.graph = {\n";
            $conf .= "        nodes = [\n";

            for ($ch = 0; $ch < $numCh; $ch++) {
                $chLabel = $channelLabels[$ch];
                foreach ($bands as $bi => $band) {
                    $type = isset($band['type']) ? $band['type'] : 'bq_peaking';
                    if (!in_array($type, PW_EQ_BAND_TYPES, true))
                        $type = 'bq_peaking';
                    $freq = floatval(isset($band['freq']) ? $band['freq'] : 1000);
                    $gain = floatval(isset($band['gain']) ? $band['gain'] : 0);
                    $q = floatval(isset($band['q']) ? $band['q'] : 1.0);
                    $conf .= "          { type = builtin label = $type name = eq_{$chLabel}_{$bi} control = { \"Freq\" = $freq \"Q\" = $q \"Gain\" = $gain } }\n";
                }
            }

            $conf .= "        ]\n";

            // Links: chain EQ bands in series per channel
            $conf .= "        links = [\n";
            for ($ch = 0; $ch < $numCh; $ch++) {
                $chLabel = $channelLabels[$ch];
                for ($bi = 1; $bi < count($bands); $bi++) {
                    $prevBi = $bi - 1;
                    $conf .= "          { output = \"eq_{$chLabel}_{$prevBi}:Out\" input = \"eq_{$chLabel}_{$bi}:In\" }\n";
                }
            }
            $conf .= "        ]\n";

            // Inputs: first EQ band of each channel
            $conf .= "        inputs = [";
            for ($ch = 0; $ch < $numCh; $ch++) {
                $chLabel = $channelLabels[$ch];
                $conf .= " \"eq_{$chLabel}_0:In\"";
            }
            $conf .= " ]\n";

            // Outputs: last EQ band of each channel
            $conf .= "        outputs = [";
            $lastBi = count($bands) - 1;
            for ($ch = 0; $ch < $numCh; $ch++) {
                $chLabel = $channelLabels[$ch];
                $conf .= " \"eq_{$chLabel}_{$lastBi}:Out\"";
            }
            $conf .= " ]\n";

            $conf .= "      }\n"; // filter.graph

            $conf .= "      capture.props = {\n";
            $conf .= "        node.name = \"$fxNodeName\"\n";
            $conf .= "        media.class = Audio/Sink\n";
            $conf .= "        audio.channels = $numCh\n";
            $conf .= "        audio.position = $groupPos\n";
            $conf .= "";
            $conf .= "      }\n";
            $conf .= "      playback.props = {\n";
            $conf .= "        node.name = \"$fxOutName\"\n";
            $conf .= "        node.passive = true\n";
            $conf .= "        node.target = \"$routeNodeName\"\n";
            $conf .= "        stream.dont-remix = true\n";
            $conf .= "        audio.channels = $numCh\n";
            $conf .= "        audio.position = $groupPos\n";
            $conf .= "";
            $conf .= "      }\n";

            $conf .= "    }\n"; // args
            $conf .= "  }\n";

            // 2. Routing combine-stream (post-effects fan-out to output groups)
            $conf .= "  # Routing hub (post-EQ): $groupName\n";
            $conf .= "  { name = libpipewire-module-combine-stream\n";
            $conf .= "    args = {\n";
            $conf .= "      combine.mode = sink\n";
            $conf .= "      node.name = \"$routeNodeName\"\n";
            $conf .= "      node.description = \"$groupName (Routing)\"\n";
            $conf .= "      combine.props = {\n";
            $conf .= "        audio.position = $groupPos\n";
            $conf .= "";
            $conf .= "      }\n";
            $conf .= "      stream.props = {\n";
            $conf .= "        stream.dont-remix = true\n";
            $conf .= "      }\n";
            $generateOutputRules($outputRules);
            $conf .= "    }\n";
            $conf .= "  }\n";

            // 3. Main combine-stream routes to filter-chain only
            $conf .= "  # Input Group: $groupName (→ EQ → Routing)\n";
            $conf .= "  { name = libpipewire-module-combine-stream\n";
            $conf .= "    args = {\n";
            $conf .= "      combine.mode = sink\n";
            $conf .= "      node.name = \"$nodeName\"\n";
            $conf .= "      node.description = \"$groupName\"\n";
            $conf .= "      combine.props = {\n";
            $conf .= "        audio.position = $groupPos\n";
            $conf .= "";
            $conf .= "      }\n";
            $conf .= "      stream.props = {\n";
            $conf .= "        stream.dont-remix = true\n";
            $conf .= "      }\n";
            $conf .= "      stream.rules = [\n";
            $conf .= "        { matches = [\n";
            $conf .= "            { media.class = \"Audio/Sink\"\n";
            $conf .= "              node.name = \"$fxNodeName\"\n";
            $conf .= "            }\n";
            $conf .= "          ]\n";
            $conf .= "          actions = {\n";
            $conf .= "            create-stream = {\n";
            $conf .= "              node.target = \"$fxNodeName\"\n";
            $conf .= "            }\n";
            $conf .= "          }\n";
            $conf .= "        }\n";
            $conf .= "      ]\n";
            $conf .= "    }\n";
            $conf .= "  }\n";

        } else {
            // ── Direct routing (no effects) ──
            // Input sources → combine-stream → output groups
            $conf .= "  # Input Group: $groupName\n";
            $conf .= "  { name = libpipewire-module-combine-stream\n";
            $conf .= "    args = {\n";
            $conf .= "      combine.mode = sink\n";
            $conf .= "      node.name = \"$nodeName\"\n";
            $conf .= "      node.description = \"$groupName\"\n";
            $conf .= "      combine.props = {\n";
            $conf .= "        audio.position = $groupPos\n";
            $conf .= "";
            $conf .= "      }\n";
            $conf .= "      stream.props = {\n";
            $conf .= "        stream.dont-remix = true\n";
            $conf .= "      }\n";
            $generateOutputRules($outputRules);
            $conf .= "    }\n";
            $conf .= "  }\n";
        }

        // ── Loopback modules for each capture/AES67 member ──
        foreach ($ig['members'] as $mi => $mbr) {
            $mbrType = isset($mbr['type']) ? $mbr['type'] : '';
            $mbrName = isset($mbr['name']) ? $mbr['name'] : "Member $mi";
            $mbrMute = isset($mbr['mute']) && $mbr['mute'];

            if ($mbrMute)
                continue;  // Don't create loopback for muted sources

            if ($mbrType === 'fppd_stream') {
                $sourceId = isset($mbr['sourceId']) ? $mbr['sourceId'] : 'fppd_stream_1';
                $needsTee = isset($streamNeedsTee[$sourceId]);

                if (!$needsTee) {
                    // Stream used by only one group — direct connection via
                    // pipewiresink target-object.  No loopback needed.
                    continue;
                }

                // Stream fans out to multiple groups via a null-sink tee.
                // Create a loopback that captures the tee's monitor and
                // plays into this input group's combine-stream.
                $teeName = "fpp_tee_" . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($sourceId));
                $loopbackName = InputGroupMemberLoopbackName($groupId, $mbr, $mi);
                $loopbackDesc = "$mbrName → $groupName";

                $volume = isset($mbr['volume']) ? floatval($mbr['volume']) / 100.0 : 1.0;

                $conf .= "  # Loopback (fppd stream fan-out via tee): $loopbackDesc\n";
                $conf .= "  { name = libpipewire-module-loopback\n";
                $conf .= "    args = {\n";
                $conf .= "      node.name = \"$loopbackName\"\n";
                $conf .= "      node.description = \"$loopbackDesc\"\n";
                $conf .= "      capture.props = {\n";
                $conf .= "        node.target = \"$teeName\"\n";
                $conf .= "        stream.capture.sink = true\n";
                $conf .= "        stream.dont-remix = true\n";
                // The tee's own layout (above).  Unpositioned, the capture
                // stream's ports are UNK, linked by port order rather than
                // by channel.
                $conf .= "        audio.channels = 2\n";
                $conf .= "        audio.position = [ FL FR ]\n";
                $conf .= "      }\n";
                $conf .= "      playback.props = {\n";
                $conf .= "        node.target = \"$nodeName\"\n";
                $conf .= "        media.class = Stream/Output/Audio\n";
                if ($volume < 0.999) {
                    $conf .= "        channelmix.volume = " . round($volume, 3) . "\n";
                }
                $conf .= "      }\n";
                $conf .= "    }\n";
                $conf .= "  }\n";
                continue;
            }

            // The node name every level lookup derives the same way.  An
            // unnamed AES67/Opus RTP/VBAN member is labelled after its instance
            // below, in the description only: the name stays the one
            // InputGroupMemberLoopbackName() gives, or no lookup would find it.
            $loopbackName = InputGroupMemberLoopbackName($groupId, $mbr, $mi);
            $mbrLabel = strval($mbrName);

            // Determine the source node target
            $sourceTarget = '';
            if ($mbrType === 'capture') {
                $cardId = isset($mbr['cardId']) ? $mbr['cardId'] : '';
                if (empty($cardId))
                    continue;
                // Use exact PipeWire node name if stored (from source picker)
                if (isset($mbr['nodeName']) && !empty($mbr['nodeName'])) {
                    $sourceTarget = $mbr['nodeName'];
                } else {
                    // Resolve from pw-dump at config generation time
                    $sourceTarget = ResolveAlsaCaptureNodeName($cardId);
                    if (empty($sourceTarget))
                        continue;
                }
            } elseif ($mbrType === 'pw_source') {
                // PipeWire Audio/Source node -- a video input's extracted audio,
                // or a node published by a plugin through fppd's
                // AudioSourceRegistry (e.g. the SMPTE plugin's LTC timecode).
                $sourceTarget = isset($mbr['nodeName']) ? $mbr['nodeName'] : '';
                if (empty($sourceTarget))
                    continue;
            } elseif ($mbrType === 'aes67_receive') {
                $aesInstId = isset($mbr['instanceId']) ? intval($mbr['instanceId']) : 0;
                if ($aesInstId <= 0)
                    continue;
                // Resolve instance ID to PipeWire node name.  fppd publishes the
                // receive stream as aes67_<slug>_recv (AES67Manager::SafeNodeName);
                // the bare instance ID is not a node name.
                $aesCfgFile = $settings['mediaDirectory'] . "/config/pipewire-aes67-instances.json";
                $sourceTarget = '';
                if (file_exists($aesCfgFile)) {
                    $aesCfg = json_decode(file_get_contents($aesCfgFile), true);
                    if ($aesCfg && isset($aesCfg['instances']) && is_array($aesCfg['instances'])) {
                        foreach ($aesCfg['instances'] as $ai) {
                            if (!is_array($ai) || !isset($ai['id']) || intval($ai['id']) !== $aesInstId)
                                continue;
                            // A missing field takes the default AES67Manager::LoadConfig()
                            // gives it, so this agrees with the node fppd creates.
                            $aesEnabled = isset($ai['enabled']) ? !empty($ai['enabled']) : true;
                            $aesMode = isset($ai['mode']) ? $ai['mode'] : 'send';
                            // fppd only runs a receive pipeline for these modes.
                            if (!$aesEnabled || ($aesMode !== 'receive' && $aesMode !== 'both'))
                                break;
                            // Slug the raw name so it matches SafeNodeName() byte for byte.
                            $aesRawName = isset($ai['name']) ? strval($ai['name']) : 'AES67';
                            $sourceTarget = 'aes67_' . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($aesRawName)) . '_recv';
                            if ($mbrLabel === '') {
                                $mbrLabel = PwConfSanitize($aesRawName) . ' (AES67)';
                            }
                            break;
                        }
                    }
                }
                if (empty($sourceTarget))
                    continue;
            } elseif ($mbrType === 'opus_rtp_receive') {
                $opusInstId = isset($mbr['instanceId']) ? intval($mbr['instanceId']) : 0;
                if ($opusInstId <= 0)
                    continue;
                // Resolve instance ID to PipeWire node name
                $opusCfgFile = $settings['mediaDirectory'] . "/config/pipewire-opus-rtp-instances.json";
                $sourceTarget = '';
                if (file_exists($opusCfgFile)) {
                    $opusCfg = json_decode(file_get_contents($opusCfgFile), true);
                    if ($opusCfg && isset($opusCfg['instances']) && is_array($opusCfg['instances'])) {
                        foreach ($opusCfg['instances'] as $oi) {
                            if (!is_array($oi) || !isset($oi['id']) || intval($oi['id']) !== $opusInstId)
                                continue;
                            // Missing fields take OpusRTPManager::LoadConfig()'s
                            // defaults, and fppd only receives in these modes.
                            $opusEnabled = isset($oi['enabled']) ? !empty($oi['enabled']) : true;
                            $opusMode = isset($oi['mode']) ? $oi['mode'] : 'send';
                            if (!$opusEnabled || ($opusMode !== 'receive' && $opusMode !== 'both'))
                                break;
                            // Slugged from the raw name, as fppd does; only the
                            // label, written into a comment and a string, is
                            // sanitized.
                            $opusRawName = isset($oi['name']) ? strval($oi['name']) : 'Opus RTP';
                            $sourceTarget = 'opusrtp_' . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($opusRawName)) . '_recv';
                            if ($mbrLabel === '') {
                                $mbrLabel = PwConfSanitize($opusRawName) . ' (Opus RTP)';
                            }
                            break;
                        }
                    }
                }
                if (empty($sourceTarget))
                    continue;
            } elseif ($mbrType === 'vban_receive') {
                $vbanInstId = isset($mbr['instanceId']) ? intval($mbr['instanceId']) : 0;
                if ($vbanInstId <= 0)
                    continue;
                // Resolve instance ID to the node.name GenerateVBANConfig()
                // gives the receive stream.  Both sides derive it from the
                // instance name through VBANNodeName(), so a rename that has
                // not been applied yet resolves to a node that is not in the
                // graph -- the same way the Opus and AES67 members behave.
                $vbanCfgFile = $settings['mediaDirectory'] . "/config/pipewire-vban-instances.json";
                $sourceTarget = '';
                if (file_exists($vbanCfgFile)) {
                    // Sanitized as GenerateVBANConfig() does, so the node name
                    // matches it and the name stays inside its comment and string.
                    $vbanCfg = PwConfSanitize(json_decode(file_get_contents($vbanCfgFile), true));
                    if ($vbanCfg && isset($vbanCfg['instances'])) {
                        foreach ($vbanCfg['instances'] as $vi) {
                            if (isset($vi['id']) && intval($vi['id']) === $vbanInstId && !empty($vi['enabled'])) {
                                $vMode = isset($vi['mode']) ? $vi['mode'] : 'receive';
                                if ($vMode !== 'receive' && $vMode !== 'both')
                                    break;
                                $sourceTarget = VBANNodeName($vi['name'], 'recv');
                                if ($mbrLabel === '') {
                                    $mbrLabel = $vi['name'] . ' (VBAN)';
                                }
                                break;
                            }
                        }
                    }
                }
                if (empty($sourceTarget))
                    continue;
            } else {
                continue;
            }
            $loopbackDesc = "$mbrLabel → $groupName";

            // Per-member volume (0-100 → 0.0-1.0), respecting mute flag
            $isMuted = isset($mbr['mute']) && $mbr['mute'] === true;
            $volume = $isMuted ? 0.0 : (isset($mbr['volume']) ? floatval($mbr['volume']) / 100.0 : 1.0);

            // Channel layout for the two ends of the loopback.
            //
            // An explicit mapping picked in the UI wins.  Failing that, when we
            // know the source's channel count and it differs from the group's,
            // pin each end to its own layout.  Without this the two streams are
            // whatever module-loopback defaults to (stereo [FL FR]) while the
            // capture side carries stream.dont-remix, which disables up/downmix
            // -- so a mono source lines up with neither FL nor FR and the member
            // passes silence instead of audio.  That is what made the SMPTE
            // plugin's mono LTC node inaudible in a stereo mix bus (issue #2754).
            $srcAudio = ResolvePipeWireNodeAudio($sourceTarget);
            $srcChannels = isset($mbr['channels']) ? intval($mbr['channels']) : 0;
            if ($srcChannels <= 0) {
                $srcChannels = $srcAudio['channels'];
            }
            $capturePos = null;
            $playbackPos = null;
            $map = isset($mbr['channelMapping']) ? $mbr['channelMapping'] : null;
            // The config file is user-editable JSON, so validate rather than
            // letting a malformed mapping throw out of the apply.
            if (is_array($map) &&
                isset($map['sourceChannels']) && is_array($map['sourceChannels']) && count($map['sourceChannels']) &&
                isset($map['groupChannels']) && is_array($map['groupChannels']) && count($map['groupChannels'])) {
                $capturePos = $map['sourceChannels'];
                $playbackPos = $map['groupChannels'];
            } elseif ($srcChannels > 0 && $srcChannels !== $groupChannels) {
                $capturePos = PipeWireChannelPositions($srcChannels);
                $playbackPos = PipeWireChannelPositions($groupChannels);
            } elseif (count($srcAudio['positions']) === $srcChannels && $srcChannels > 0) {
                // Same width: the capture end takes the source's own layout.
                // Left unpositioned (with dont-remix) its ports are UNK, so
                // they are linked by port order rather than by channel, and
                // the graph shows them as UNK.
                $capturePos = $srcAudio['positions'];
            }

            $conf .= "  # Loopback: $loopbackDesc\n";
            $conf .= "  { name = libpipewire-module-loopback\n";
            $conf .= "    args = {\n";
            $conf .= "      node.name = \"$loopbackName\"\n";
            $conf .= "      node.description = \"$loopbackDesc\"\n";
            $conf .= "      capture.props = {\n";
            $conf .= "        node.target = \"$sourceTarget\"\n";
            $conf .= "        media.class = Stream/Input/Audio\n";
            $conf .= "        stream.dont-remix = true\n";
            $conf .= "        resample.disable = false\n";

            if ($capturePos !== null) {
                $conf .= "        audio.channels = " . count($capturePos) . "\n";
                $conf .= "        audio.position = [ " . implode(" ", $capturePos) . " ]\n";
            }

            $conf .= "      }\n";
            $conf .= "      playback.props = {\n";
            $conf .= "        node.target = \"$nodeName\"\n";
            $conf .= "        media.class = Stream/Output/Audio\n";
            $conf .= "        resample.disable = false\n";

            // Per-member volume via channelmix
            if ($volume < 0.999) {
                $conf .= "        channelmix.volume = " . round($volume, 3) . "\n";
            }

            if ($playbackPos !== null) {
                $conf .= "        audio.channels = " . count($playbackPos) . "\n";
                $conf .= "        audio.position = [ " . implode(" ", $playbackPos) . " ]\n";
                // Widening the capture end's layout (mono LTC into a stereo bus)
                // needs an explicit upmix.  dont-remix is deliberately absent on
                // this end so the mix can happen at all.
                if (count($playbackPos) > count($capturePos)) {
                    $conf .= "        channelmix.upmix = true\n";
                }
            }

            $conf .= "      }\n";
            $conf .= "    }\n";
            $conf .= "  }\n";
        }

        // Output routing is handled by the combine-stream's stream.rules
        // above — no separate routing loopback modules needed.
    }

    $conf .= "]\n";

    return $conf;
}

/////////////////////////////////////////////////////////////////////////////
// Helper: true when the board has no real sound card -- i.e. there is at least
// one enabled group with members, and every one of those members is the
// synthetic snd-dummy card.  Used to substitute a null sink for the full
// adapter/filter-chain/combine-stream graph.  Matches 'Dummy' exactly, the
// same test buildSimplePipeWireGroupsConf() uses, so the boot-time C++ path
// and this one always agree about which config to write.
function GroupsAreDummyOnly($groups)
{
    if (!is_array($groups) || empty($groups)) {
        return false;
    }
    $sawMember = false;
    foreach ($groups as $group) {
        if (!isset($group['enabled']) || !$group['enabled']) {
            continue;
        }
        if (!isset($group['members']) || !is_array($group['members'])) {
            continue;
        }
        foreach ($group['members'] as $member) {
            $cardId = isset($member['cardId']) ? trim(strval($member['cardId'])) : '';
            if ($cardId === '') {
                continue;
            }
            if ($cardId !== 'Dummy') {
                return false;
            }
            $sawMember = true;
        }
    }
    return $sawMember;
}

/////////////////////////////////////////////////////////////////////////////
// Helper: Generate PipeWire combine-stream config from groups
// Re-decide the USB headroom in the boot-time 95-fpp-alsa-sink.conf for the
// groups being applied here, and rewrite it if the answer changed.
//
// That conf is written once per boot by fppinit, which picks each USB card's
// api.alsa.headroom from the audio groups as they stood at the time -- see
// pipewireGroupSizeByCard() in src/boot/FPPINIT_Audio.cpp for why the answer
// depends on the groups at all.  Editing a group here can invalidate it, and in
// the direction that matters: moving a second card into a USB card's group makes
// that card a follower, but its boot adapter would keep the sole-sink headroom
// until the next reboot, which is exactly the crackle the headroom exists to
// prevent.  Rewriting it now keeps the conf and the graph in agreement, and the
// caller's restart is what makes PipeWire read it.
//
// Only fpp_alsa_* sink adapters already carrying a USB headroom value are
// touched.  Non-USB adapters are written with 256 and are never a candidate, so
// the value on the line is itself a reliable marker of which cards are in scope
// -- which matters because the conf records normalised node names, not card IDs,
// and a card dropped from every group must still be walked back down.
//
// Returns true if the file changed, i.e. the stack needs a restart to pick it up.
function SyncBootAdapterUsbHeadroom($groups, $SUDO)
{
    $confPath = "/etc/pipewire/pipewire.conf.d/95-fpp-alsa-sink.conf";
    $conf = @file_get_contents($confPath);
    if ($conf === false || $conf === '')
        return false;

    // Normalised node suffixes of cards sharing a group with another sink.
    // Same rule as $cardSharesGroup in GeneratePipeWireGroupsConfig().
    $sharedNorm = array();
    foreach ($groups as $group) {
        if (!isset($group['enabled']) || !$group['enabled'])
            continue;
        if (!isset($group['members']) || count($group['members']) < 2)
            continue;
        foreach ($group['members'] as $member) {
            if (empty($member['cardId']))
                continue;
            $sharedNorm[preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($member['cardId']))] = true;
        }
    }

    $seenShared = array();
    $updated = preg_replace_callback(
        '/(node\.name = "fpp_alsa_([a-z0-9_]+)"(?:(?!node\.name)[\s\S])*?api\.alsa\.headroom = )(\d+)/',
        function ($m) use ($sharedNorm, &$seenShared) {
            $current = intval($m[3]);
            if ($current != 1024 && $current != 4096)
                return $m[0]; // non-USB (256) — not ours to touch
            $shared = !empty($sharedNorm[$m[2]]);
            if ($shared)
                $seenShared[$m[2]] = true;
            return $m[1] . ($shared ? 4096 : 1024);
        },
        $conf
    );
    if ($updated === null)
        return false;

    // Keep the marker fppinit compares against in step with the values above,
    // so its boot-time fast path does not see a mismatch it would answer with a
    // full (slow) re-probe.  See alsaSinkConfUsbHeadroomTag() in FPPINIT_Audio.cpp.
    $sharedList = array_keys($seenShared);
    sort($sharedList);
    $tag = "# usb shared-group cards:" . (empty($sharedList) ? "" : " " . implode(" ", $sharedList));
    $updated = preg_replace('/^# usb shared-group cards:.*$/m', $tag, $updated, 1, $tagCount);
    if (!$tagCount) {
        // Conf predates the marker (generation <= 6): fppinit will rewrite the
        // whole file on the next boot because the generation tag no longer
        // matches, so leave the header alone rather than half-upgrading it.
    }

    if ($updated === $conf)
        return false;

    $tmpFile = tempnam(sys_get_temp_dir(), 'fpp_pw_sink_');
    file_put_contents($tmpFile, $updated);
    exec($SUDO . " cp " . escapeshellarg($tmpFile) . " " . escapeshellarg($confPath));
    exec($SUDO . " chmod 644 " . escapeshellarg($confPath));
    unlink($tmpFile);
    return true;
}

/////////////////////////////////////////////////////////////////////////////
// Keep the graph clock in the boot-time 95-fpp-alsa-sink.conf in step with
// where the audio is going.
//
// fppinit pins default.clock.rate to whatever the selected sound card ends up
// clocked at, because a graph at any other rate makes that card's adapter
// resample on every cycle.  A fixed-clock cape (an AM62x PCM5102A cannot do
// better than 88200) therefore puts the whole graph at 88.2 kHz.  That is the
// right answer while the card is being played to -- and the wrong one when the
// only output is an AES67 sender, which is 48 kHz on the wire: nothing is
// listening to the card, yet PipeWire resamples every AES67 buffer down from
// 88.2 kHz.  Measured on such a board (2 channels, 1 ms packets): the graph
// clock at 48 kHz instead of 88.2 cut combined fppd + pipewire CPU from 57.6%
// to 41.7% of a core, and removed the per-buffer source-gap reports the
// rate conversion causes.
//
// So when every member of every enabled group is an AES67 sender, run the
// graph at 48000.  With AES67GraphClockPriority set, do so whenever any enabled
// group holds an AES67 sender, even beside a card: the card's adapter then
// resamples 48 kHz up to its own clock instead of PipeWire converting every
// AES67 buffer down.  The card's own rate is recorded on a marker line the first
// time it is overridden, and put back as soon as a card rejoins a group.
// fppinit's cache check does not compare default.clock.rate, so the override
// survives a reboot; a full re-probe (a card added or removed) rewrites the
// file with the card's rate, which is correct and merely unoptimised until the
// next time the groups are applied.
//
// Returns true if the file changed, i.e. the stack needs a restart to pick it up.
function SyncBootGraphClock($groups, $SUDO, $aes67Priority = false)
{
    $confPath = "/etc/pipewire/pipewire.conf.d/95-fpp-alsa-sink.conf";
    $conf = @file_get_contents($confPath);
    if ($conf === false || $conf === '')
        return false;
    if (!preg_match('/^(\s*default\.clock\.rate\s*=\s*)(\d+)\s*$/m', $conf, $m))
        return false;
    $current = intval($m[2]);

    $sawAes67 = false;
    $sawOther = false;
    foreach ($groups as $group) {
        if (!isset($group['enabled']) || !$group['enabled'])
            continue;
        if (!isset($group['members']))
            continue;
        foreach ($group['members'] as $member) {
            $cardId = isset($member['cardId']) ? trim(strval($member['cardId'])) : '';
            if ($cardId === '')
                continue;
            if (strpos($cardId, 'aes67_') === 0)
                $sawAes67 = true;
            else
                $sawOther = true;
        }
    }
    // $aes67Priority is the AES67GraphClockPriority setting: the stream's rate
    // wins even when a card shares a group with it, and the card's adapter
    // converts up to its own clock.
    $aes67Only = $sawAes67 && ($aes67Priority || !$sawOther);

    $marker = '/^# card clock rate: (\d+)\s*$/m';
    $cardRate = preg_match($marker, $conf, $mm) ? intval($mm[1]) : $current;
    $target = $aes67Only ? 48000 : $cardRate;

    $updated = preg_replace('/^(\s*default\.clock\.rate\s*=\s*)\d+/m', '${1}' . $target, $conf, 1);
    $updated = preg_replace('/^# card clock rate: \d+[ \t]*\n?/m', '', $updated, 1);
    if ($aes67Only && $cardRate != 48000) {
        // Record the card's rate, ahead of context.properties so a generated
        // file's header stays intact.
        $updated = preg_replace('/^context\.properties\s*=/m',
            "# card clock rate: " . $cardRate . "\ncontext.properties =", $updated, 1);
    }
    if ($updated === null || $updated === $conf)
        return false;

    $tmpFile = tempnam(sys_get_temp_dir(), 'fpp_pw_sink_');
    file_put_contents($tmpFile, $updated);
    exec($SUDO . " cp " . escapeshellarg($tmpFile) . " " . escapeshellarg($confPath));
    exec($SUDO . " chmod 644 " . escapeshellarg($confPath));
    unlink($tmpFile);
    return true;
}

function GeneratePipeWireGroupsConfig($groups, $returnCardMap = false)
{
    global $SUDO, $settings;
    $groups = PwConfSanitize($groups);

    // Passive links let the graph reach idle so PipeWire can suspend the card.
    // A non-passive playback link keeps the ALSA sink running forever, so the
    // whole chain (combine -> filter-chain -> sink, plus any resampling) is
    // recomputed every quantum even with nothing playing -- measured at 4-5% of
    // a core on single-core boards.  Kept in sync with the Simple-mode C++
    // generator in FPPINIT_Audio.cpp; defaults on, settable so it can be turned
    // off if a card misbehaves coming out of suspend.
    $passiveLine = (!isset($settings['PipeWirePassiveSinks']) || $settings['PipeWirePassiveSinks'] != '0')
        ? "        node.passive = true\n"
        : "";

    $channelPositions = array(
        1 => "[ MONO ]",
        2 => "[ FL FR ]",
        3 => "[ FL FR FC ]",
        4 => "[ FL FR RL RR ]",
        5 => "[ FL FR FC RL RR ]",
        6 => "[ FL FR FC LFE RL RR ]",
        7 => "[ FL FR FC LFE RL RR RC ]",
        8 => "[ FL FR FC LFE RL RR SL SR ]"
    );

    $channelPositionArrays = array(
        1 => array("MONO"),
        2 => array("FL", "FR"),
        3 => array("FL", "FR", "FC"),
        4 => array("FL", "FR", "RL", "RR"),
        5 => array("FL", "FR", "FC", "RL", "RR"),
        6 => array("FL", "FR", "FC", "LFE", "RL", "RR"),
        7 => array("FL", "FR", "FC", "LFE", "RL", "RR", "RC"),
        8 => array("FL", "FR", "FC", "LFE", "RL", "RR", "SL", "SR")
    );

    $conf = "# Auto-generated by FPP - PipeWire Audio Output Groups\n";
    $conf .= "# Do not edit manually - managed via FPP UI\n\n";

    // No real sound card: every enabled member resolved to the synthetic
    // snd-dummy.  Emit a null sink instead of the normal
    // hw:Dummy adapter -> filter-chain -> combine-stream graph, which would
    // pin the dummy PCM open and cycle the graph at the quantum rate forever
    // (~47 wakeups/s, 4% of a core on a single-core board) for audio that can
    // never be heard.  fppd still needs a sink so media playback runs in real
    // time and sequence timing holds, and a null sink suspends when idle.
    // Must use the `adapter` factory -- spa-node-factory yields no usable
    // ports and linking fails.  Mirrors buildSimplePipeWireGroupsConf() in
    // src/boot/FPPINIT_Audio.cpp; keep the two in sync.
    if (GroupsAreDummyOnly($groups)) {
        $rate = isset($settings['PipeWireSampleRate']) ? intval($settings['PipeWireSampleRate']) : 48000;
        if ($rate <= 0) {
            $rate = 48000;
        }
        $conf .= "# No sound card detected - a null sink keeps media playback (and so\n";
        $conf .= "# sequence timing) working while letting the graph park when idle.\n";
        $conf .= "context.objects = [\n";
        $conf .= "  { factory = adapter\n";
        $conf .= "    args = {\n";
        $conf .= "      factory.name = support.null-audio-sink\n";
        $conf .= "      node.name = \"fpp_group_default\"\n";
        $conf .= "      node.description = \"FPP Audio (no sound card)\"\n";
        $conf .= "      media.class = \"Audio/Sink\"\n";
        $conf .= "      audio.rate = $rate\n";
        $conf .= "      audio.channels = 2\n";
        $conf .= "      audio.position = [ FL FR ]\n";
        $conf .= "      monitor.channel-volumes = true\n";
        $conf .= "    }\n";
        $conf .= "    " . PW_NOFAIL_FLAG . "\n";
        $conf .= "  }\n";
        $conf .= "]\n";
        if ($returnCardMap) {
            return array('conf' => $conf, 'cardNodeMap' => array());
        }
        return $conf;
    }

    // -----------------------------------------------------------
    // Query existing PipeWire sink node names so we can match the
    // combine-stream rules against nodes that already exist
    // (created by WirePlumber or the 95-fpp-alsa-sink config).
    //
    // We build TWO maps for robust resolution:
    //   1. sinkCardIdMap:  ALSA card ID string → PipeWire node.name
    //      (primary — stable across reboots, no card-number dependency)
    //   2. sinkCardNumMap: ALSA card number → PipeWire node.name
    //      (fallback)
    //
    // Card IDs are read from /proc/asound/cardN/id which is the kernel's
    // stable identifier (e.g. "S3", "ICUSBAUDIO7D").
    // -----------------------------------------------------------
    // Boot-time fpp_alsa_* adapters, read from the conf that declares them
    // rather than from the live graph.
    //
    // Whether this function must emit a custom adapter for a card cannot be
    // decided from whether the node currently exists, because an fpp_alsa_* node
    // exists precisely when FPP declared it -- and one of the two places it can
    // be declared is the conf this function is generating.  Deciding from live
    // state therefore feeds back on itself: the adapter is present, so it is
    // judged unnecessary and dropped; the next restart removes it, so it is
    // judged necessary and re-added.  The config oscillated between two shapes,
    // every apply differed from the last, and in the half of the cycle where the
    // adapter was dropped its member targeted a node that did not exist -- a
    // silent output.  (Observed on a vc4hdmi0 the boot probe skips as IEC958.)
    //
    // 95-fpp-alsa-sink.conf is unaffected by what happens here, so asking it
    // "does something else already provide this adapter" is stable.
    $bootAdapterChannels = array(); // node.name => declared audio.channels
    $bootConf = @file_get_contents("/etc/pipewire/pipewire.conf.d/95-fpp-alsa-sink.conf");
    if ($bootConf) {
        if (preg_match_all('/node\.name\s*=\s*"(fpp_alsa_[a-z0-9_]+)"(.*?)audio\.channels\s*=\s*(\d+)/s',
                           $bootConf, $bm, PREG_SET_ORDER)) {
            foreach ($bm as $row) {
                $bootAdapterChannels[$row[1]] = intval($row[3]);
            }
        }
    }

    // Cards FPP owns outright, from the "# cards:" line fppinit writes into the
    // same conf (alsaSinkConfCardsTag in FPPINIT_Audio.cpp).  fppinit builds
    // 50-fpp-suppress-alsa-dupes.conf from that same card list, so WirePlumber's
    // device is disabled for every one of them: an alsa_output.* node for such a
    // card never exists again, whatever the live graph shows at this moment (it
    // can predate the rule taking effect).  A group saved with that name targets
    // nothing, and nothing reports it -- the filter-chain simply never links.
    $bootOwnedCardIds = array(); // normalised ALSA card ID => true
    if ($bootConf && preg_match('/^# cards:(.*)$/m', $bootConf, $cm)) {
        foreach (preg_split('/\s+/', trim($cm[1]), -1, PREG_SPLIT_NO_EMPTY) as $c) {
            $bootOwnedCardIds[$c] = true;
        }
    }

    // What the custom adapters in the CURRENT graph were built with.
    //
    // Deciding between hw: and sysdefault: needs the card's capability list,
    // which is only readable while the card is free.  With it busy -- which it
    // is whenever a show is playing -- /proc reports the single format the
    // device is RUNNING, never the IEC958-only capability that made sysdefault:
    // necessary, so the decision silently flips back to hw:.  The next apply,
    // with the card idle, flips it back.  That made every apply during playback
    // differ from the one before it, so the gate below could never conclude
    // "nothing changed" and every apply restarted the stack mid-show.
    //
    // The running graph was built from a probe taken when the card was free, so
    // it is the best evidence available; carry it forward rather than re-deriving
    // it from a device that cannot answer.
    $prevAdapters = array(); // node.name => ['path' => ..., 'format' => ...]
    $prevConf = @file_get_contents("/etc/pipewire/pipewire.conf.d/97-fpp-audio-groups.conf");
    if ($prevConf) {
        if (preg_match_all('/node\.name\s*=\s*"(fpp_alsa_[a-z0-9_]+)".*?api\.alsa\.path\s*=\s*"([^"]+)".*?audio\.format\s*=\s*"([^"]+)"/s',
                           $prevConf, $pm, PREG_SET_ORDER)) {
            foreach ($pm as $row) {
                $prevAdapters[$row[1]] = array('path' => $row[2], 'format' => $row[3]);
            }
        }
    }

    $existingSinks = array(); // node.name => true
    $sinkCardNumMap = array(); // ALSA card number (int) => node.name
    $sinkCardIdMap = array();  // ALSA card ID (string) => node.name
    $sinkCardRateMap = array(); // ALSA card ID (string) => negotiated audio.rate (int)
    $sinkNodeCardIdMap = array(); // node.name => ALSA card ID (string) it plays out of
    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp";
    $pwDumpJson = '';
    exec($SUDO . " " . $env . " pw-dump 2>/dev/null", $pwDumpLines);
    $pwDumpJson = implode("\n", $pwDumpLines);
    unset($pwDumpLines);
    $pwDumpData = json_decode($pwDumpJson, true);
    unset($pwDumpJson);
    if (is_array($pwDumpData)) {
        foreach ($pwDumpData as $obj) {
            if (!isset($obj['type']) || $obj['type'] !== 'PipeWire:Interface:Node')
                continue;
            $props = isset($obj['info']['props']) ? $obj['info']['props'] : array();
            $nodeName = isset($props['node.name']) ? $props['node.name'] : '';
            $mediaClass = isset($props['media.class']) ? $props['media.class'] : '';
            if ($nodeName && $mediaClass === 'Audio/Sink') {
                $existingSinks[$nodeName] = isset($props['audio.channels']) ? intval($props['audio.channels']) : 2;
                $cn = -1;

                // WirePlumber-managed sinks have alsa.card set directly.
                if (isset($props['alsa.card'])) {
                    $cn = intval($props['alsa.card']);
                }
                // FPP-created and WP sinks may have api.alsa.path
                // (e.g. "hw:0", "hw:S3", "front:3").
                if ($cn < 0 && isset($props['api.alsa.path'])) {
                    $alsaPath = $props['api.alsa.path'];
                    // Match hw:X, front:X, surround*:X, iec958:X, default:X etc.
                    if (preg_match('/^[a-zA-Z0-9_]+:(\w+)/', $alsaPath, $hm)) {
                        $dev = $hm[1];
                        if (ctype_digit($dev)) {
                            $cn = intval($dev);
                        } else {
                            // Stable card ID — resolve via /proc/asound
                            $cn = ResolveCardIdToNumber($dev);
                        }
                    }
                }

                if ($cn >= 0) {
                    // FPP-managed nodes (fpp_alsa_*) always take priority over
                    // WirePlumber auto-discovered nodes for the same device.
                    $isFppNode = (strpos($nodeName, 'fpp_alsa_') === 0);
                    if ($isFppNode || !isset($sinkCardNumMap[$cn])) {
                        $sinkCardNumMap[$cn] = $nodeName;
                    }
                    // Reverse-resolve card number → stable ALSA card ID
                    // via /proc/asound/cardN/id so we can look up by cardId directly.
                    $cardIdFromProc = @file_get_contents("/proc/asound/card$cn/id");
                    if ($cardIdFromProc !== false) {
                        $cardIdFromProc = trim($cardIdFromProc);
                        if (!empty($cardIdFromProc)) {
                            if ($isFppNode || !isset($sinkCardIdMap[$cardIdFromProc])) {
                                $sinkCardIdMap[$cardIdFromProc] = $nodeName;
                            }
                            // Reverse direction: unlike cardId => node, which
                            // has to pick a winner per card, a node plays out
                            // of exactly one card, so this never contends.
                            $sinkNodeCardIdMap[$nodeName] = $cardIdFromProc;
                            // Capture the rate WirePlumber negotiated for this device.
                            $nodeRate = isset($props['audio.rate']) ? intval($props['audio.rate']) : 0;
                            if ($nodeRate > 0 && !isset($sinkCardRateMap[$cardIdFromProc])) {
                                $sinkCardRateMap[$cardIdFromProc] = $nodeRate;
                            }
                        }
                    }
                }
            }
        }
    }
    unset($pwDumpData);

    // Resolve card IDs to PipeWire node names.
    // Priority order:
    //   0. FPP adapter named for this card's stable ALSA ID (live, or declared
    //      in the boot conf for a present card)
    //   1. Previously-stored nodeTarget in member JSON (validated against its
    //      card; never a WirePlumber name for a card FPP owns)
    //   2. Direct cardId→nodeName via sinkCardIdMap (no card-number dependency)
    //   3. cardId→cardNum→nodeName via sinkCardNumMap (legacy fallback)
    //   4. Create FPP ALSA adapter if card exists but has no PipeWire sink
    //   5. Skip card with warning (card not physically present)
    $cardNodeMap = array();   // cardId -> PipeWire node name
    $unresolvedCards = array();
    $customAlsaAdaptersForUnresolved = array(); // cardId -> adapter info for cards with no PipeWire sink

    foreach ($groups as $group) {
        if (!isset($group['enabled']) || !$group['enabled'])
            continue;
        if (!isset($group['members']) || empty($group['members']))
            continue;
        foreach ($group['members'] as $member) {
            $cardId = isset($member['cardId']) ? $member['cardId'] : '';
            if (empty($cardId) || isset($cardNodeMap[$cardId]))
                continue;

            // AES67 virtual sinks: cardId starts with "aes67_"
            if (strpos($cardId, 'aes67_') === 0) {
                // Look up the instance from the AES67 config to get node name
                $aes67File = $settings['mediaDirectory'] . "/config/pipewire-aes67-instances.json";
                if (file_exists($aes67File)) {
                    $aes67Json = json_decode(file_get_contents($aes67File), true);
                    if ($aes67Json && isset($aes67Json['instances'])) {
                        $aes67InstId = intval(str_replace('aes67_', '', $cardId));
                        foreach ($aes67Json['instances'] as $ai) {
                            if (isset($ai['id']) && intval($ai['id']) === $aes67InstId && isset($ai['enabled']) && $ai['enabled']) {
                                $aesNodeName = 'aes67_' . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($ai['name'])) . '_send';
                                $cardNodeMap[$cardId] = $aesNodeName;
                                break;
                            }
                        }
                    }
                }
                if (!isset($cardNodeMap[$cardId])) {
                    $unresolvedCards[] = $cardId . " (AES67 instance not found or disabled)";
                }
                continue;
            }

            // Opus RTP virtual sinks: cardId starts with "opusrtp_"
            if (strpos($cardId, 'opusrtp_') === 0) {
                $opusFile = $settings['mediaDirectory'] . "/config/pipewire-opus-rtp-instances.json";
                if (file_exists($opusFile)) {
                    $opusJson = json_decode(file_get_contents($opusFile), true);
                    if ($opusJson && isset($opusJson['instances'])) {
                        $opusInstId = intval(str_replace('opusrtp_', '', $cardId));
                        foreach ($opusJson['instances'] as $oi) {
                            if (isset($oi['id']) && intval($oi['id']) === $opusInstId && isset($oi['enabled']) && $oi['enabled']) {
                                $opusNodeName = 'opusrtp_' . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($oi['name'])) . '_send';
                                $cardNodeMap[$cardId] = $opusNodeName;
                                break;
                            }
                        }
                    }
                }
                if (!isset($cardNodeMap[$cardId])) {
                    $unresolvedCards[] = $cardId . " (Opus RTP instance not found or disabled)";
                }
                continue;
            }

            // VBAN virtual sinks: cardId starts with "vban_"
            if (strpos($cardId, 'vban_') === 0) {
                $vbanFile = $settings['mediaDirectory'] . "/config/pipewire-vban-instances.json";
                if (file_exists($vbanFile)) {
                    $vbanJson = json_decode(file_get_contents($vbanFile), true);
                    if ($vbanJson && isset($vbanJson['instances'])) {
                        $vbanInstId = intval(str_replace('vban_', '', $cardId));
                        foreach ($vbanJson['instances'] as $vi) {
                            if (isset($vi['id']) && intval($vi['id']) === $vbanInstId && isset($vi['enabled']) && $vi['enabled']) {
                                $vMode = isset($vi['mode']) ? $vi['mode'] : 'receive';
                                if ($vMode !== 'send' && $vMode !== 'both')
                                    break;
                                $cardNodeMap[$cardId] = VBANNodeName($vi['name'], 'send');
                                break;
                            }
                        }
                    }
                }
                if (!isset($cardNodeMap[$cardId])) {
                    $unresolvedCards[] = $cardId . " (VBAN instance not found, disabled, or not a sender)";
                }
                continue;
            }

            // FPP adapter names encode the stable ALSA card ID. Prefer the
            // matching adapter over a cached target from another card.  A
            // present card with a boot-time adapter declared for it resolves to
            // that adapter even while the node is missing from the graph (the
            // stack mid-restart, or the device briefly busy at PipeWire start):
            // its WirePlumber node is suppressed, so nothing else can serve it.
            $cidNorm = preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($cardId));
            $fppTarget = 'fpp_alsa_' . $cidNorm;
            $cardNum = ResolveCardIdToNumber($cardId);
            if (isset($existingSinks[$fppTarget])
                || ($cardNum >= 0 && isset($bootAdapterChannels[$fppTarget]))) {
                $cardNodeMap[$cardId] = $fppTarget;
                continue;
            }
            // A card FPP owns has no WirePlumber node, so no non-FPP name is an
            // answer for it -- cached or live.  See $bootOwnedCardIds.
            $cardOwnedByFpp = isset($bootOwnedCardIds[$cidNorm]);
            // With that adapter absent, the cached target still has to be
            // disqualified before the fallbacks below can reach it.  A cached
            // nodeTarget is only evidence about the card it was resolved for:
            // point a member at a different sound card and the stale value can
            // still name a live sink, which Priority 1 accepts and then caches
            // as this card's hardware for every member using it (issue #2894).
            // Two independent ways to catch that, needed because neither
            // covers the other's case:
            //   - the name.  fpp_alsa_* encodes the stable ALSA card ID, so a
            //     mismatch shows up even while the node is not in the graph.
            //   - the graph.  Any live sink resolves to the card it plays out
            //     of, which is what settles WirePlumber-named targets, whose
            //     names say nothing about the card.
            // A target no live sink accounts for and no fpp_alsa_ name to read
            // is left alone: it is the unplugged-device case Priority 4 exists
            // to serve, and the card-derived lookups cannot answer it either.
            // The exception is a WirePlumber name cached for a card FPP now
            // owns (it was hot-plugged, or saved before the suppression rule
            // existed): that node is gone for good, not merely unplugged.
            if (isset($member['nodeTarget']) && !empty($member['nodeTarget'])) {
                $cachedTarget = $member['nodeTarget'];
                $cachedIsFppAdapter = (strpos($cachedTarget, 'fpp_alsa_') === 0);
                $cachedTargetCardId = isset($sinkNodeCardIdMap[$cachedTarget])
                    ? $sinkNodeCardIdMap[$cachedTarget] : '';
                if (($cachedIsFppAdapter && $cachedTarget !== $fppTarget)
                    || (!$cachedIsFppAdapter && $cardOwnedByFpp)
                    || (!empty($cachedTargetCardId) && $cachedTargetCardId !== $cardId)) {
                    unset($member['nodeTarget']);
                }
            }

            // Priority 1: Previously-stored nodeTarget from last successful Apply
            if (isset($member['nodeTarget']) && !empty($member['nodeTarget'])) {
                $storedTarget = $member['nodeTarget'];
                // Verify it still exists in PipeWire; if so, use it directly
                if (isset($existingSinks[$storedTarget])) {
                    $cardNodeMap[$cardId] = $storedTarget;
                    continue;
                }
                // Even if not currently in PipeWire (device unplugged), the
                // WirePlumber node name is deterministic and will be correct
                // when the device reappears.  Use it as a last-resort below.
            }

            // Priority 2: Direct cardId → node name (no card-number dependency)
            if (isset($sinkCardIdMap[$cardId])
                && !($cardOwnedByFpp && strpos($sinkCardIdMap[$cardId], 'fpp_alsa_') !== 0)) {
                $cardNodeMap[$cardId] = $sinkCardIdMap[$cardId];
                continue;
            }

            // Priority 3: cardId → card number → node name
            if ($cardNum >= 0 && isset($sinkCardNumMap[$cardNum])
                && !($cardOwnedByFpp && strpos($sinkCardNumMap[$cardNum], 'fpp_alsa_') !== 0)) {
                $cardNodeMap[$cardId] = $sinkCardNumMap[$cardNum];
                continue;
            }

            // Priority 4: Use stored nodeTarget even though device isn't present
            // WirePlumber names are deterministic (based on USB VID/PID/serial),
            // so the stored name will be correct when the device reappears --
            // unless FPP owns the card, which the disqualification above has
            // already handled by dropping the name.
            // However, fpp_alsa_* nodes require a physical ALSA device — if the
            // card isn't present we must NOT create an adapter for it (PipeWire
            // crashes fatally trying to open a missing ALSA device).
            if (isset($member['nodeTarget']) && !empty($member['nodeTarget'])) {
                if (strpos($member['nodeTarget'], 'fpp_alsa_') === 0) {
                    $p4CardNum = ResolveCardIdToNumber($cardId);
                    if ($p4CardNum < 0) {
                        $unresolvedCards[] = $cardId . " (device unplugged — will be restored when reconnected)";
                        continue;
                    }
                }
                $cardNodeMap[$cardId] = $member['nodeTarget'];
                continue;
            }

            // Could not resolve — if the ALSA card is present but has no
            // PipeWire sink (e.g. HDMI with profile=Off, disabled WirePlumber
            // device), create an FPP ALSA adapter node for it.
            // First verify the PCM device can actually be opened (HDMI outputs
            // fail if nothing is connected to the port).
            if ($cardNum >= 0) {
                $testOutput = shell_exec("timeout 2 aplay -D hw:$cardId --dump-hw-params /dev/zero 2>&1");
                $canOpen = (strpos($testOutput, 'HW Params') !== false);
                // Also verify card supports standard PCM formats (not IEC958/passthrough only)
                $hasPcmFmt = (strpos($testOutput, 'S16_LE') !== false || strpos($testOutput, 'S24_LE') !== false
                    || strpos($testOutput, 'S24_3LE') !== false || strpos($testOutput, 'S32_LE') !== false);
                // On some hardware (e.g. Pi Zero 2 W vc4-hdmi with KMS), the
                // raw hw: device only exposes IEC958_SUBFRAME_LE.  PipeWire's
                // SPA ALSA plugin fatally crashes when it encounters IEC958-only
                // hw: devices because it tries to open a passthrough variant
                // (appending "p" to the card name) which doesn't exist.  Using
                // sysdefault: instead routes through ALSA's dmix/plug layer
                // which handles the IEC958-to-PCM format conversion and avoids
                // the passthrough probe crash.
                $needsSysdefault = false;
                if ($canOpen && !$hasPcmFmt
                    && strpos($testOutput, 'IEC958_SUBFRAME_LE') !== false) {
                    $sysOutput = shell_exec("timeout 2 aplay -D sysdefault:$cardId --dump-hw-params /dev/zero 2>&1");
                    $sysCanOpen = (strpos($sysOutput, 'HW Params') !== false);
                    $sysHasPcm = (strpos($sysOutput, 'S16_LE') !== false || strpos($sysOutput, 'S24_LE') !== false
                        || strpos($sysOutput, 'S24_3LE') !== false || strpos($sysOutput, 'S32_LE') !== false);
                    if ($sysCanOpen && $sysHasPcm) {
                        $hasPcmFmt = true;
                        $needsSysdefault = true;
                        $testOutput = $sysOutput;
                    }
                }
                if ($canOpen && $hasPcmFmt) {
                    $cidNorm = preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($cardId));
                    $adapterName = 'fpp_alsa_' . $cidNorm;
                    $cardNodeMap[$cardId] = $adapterName;
                    // "No PipeWire sink for this card" does not mean no adapter
                    // exists.  A card FPP owns statically in 95-fpp-alsa-sink.conf
                    // has WirePlumber's device deliberately disabled for it
                    // (50-fpp-suppress-alsa-dupes.conf, written by
                    // ensureWirePlumberAlsaDupeSuppression in FPPINIT_Audio.cpp),
                    // so the sink search above finds nothing and lands here --
                    // and declaring our own would put two adapters on one PCM
                    // under one node.name.  The loser's snd_pcm_open() then
                    // returns EBUSY and hangs whatever played to it, which is
                    // the very failure the suppression rule exists to prevent.
                    //
                    // Channels are not a reason to duplicate either: fppinit
                    // regenerates the boot conf when its adapter has fewer
                    // channels than the card needs (see the "adapter has N
                    // channels but card needs M" path in FPPINIT_Audio.cpp), so
                    // the boot node is kept adequate on that side.
                    if (isset($bootAdapterChannels[$adapterName])) {
                        continue;
                    }
                    if (!isset($customAlsaAdaptersForUnresolved[$cardId])) {
                        // Detect channels from ALSA HW params.  A continuous
                        // range "[lo hi]" (e.g. bcm2835 onboard analog reports
                        // "[1 8]" due to 8 mixer subdevices, not 8 physical
                        // outputs) must default to stereo — opening it as 8ch
                        // feeds garbled high-pitched audio to a stereo DAC.
                        // Only fixed/discrete declarations use the max value.
                        $unresolvedMaxCh = 2;
                        if (preg_match('/CHANNELS\[?\d*\]?:\s+(.+)/i', $testOutput, $chM)) {
                            $chLine = $chM[1];
                            preg_match_all('/\d+/', $chLine, $chNums);
                            if (!empty($chNums[0])) {
                                $cn = array_map('intval', $chNums[0]);
                                if (strpos($chLine, '[') !== false && count($cn) >= 2) {
                                    // Continuous range [lo hi]: prefer stereo within range.
                                    $unresolvedMaxCh = min(max(2, $cn[0]), end($cn));
                                } else {
                                    $unresolvedMaxCh = min(8, max($cn));
                                }
                            }
                        }
                        // Known multi-channel I2S cards override the stereo
                        // range clamp above (issue #2620).  Match against the
                        // card's /proc/asound/cards entry, which carries the
                        // driver name (the card ID alone does not).
                        $procCards = @file_get_contents('/proc/asound/cards');
                        if (!empty($procCards)
                            && preg_match('/^\s*' . intval($cardNum) . '\s+\[[^\]]*\]:\s*(.*)$/m', $procCards, $pcM)) {
                            $unresolvedMaxCh = min(8, max($unresolvedMaxCh, PipeWireCardChannelQuirk($pcM[1])));
                        }
                        // Detect best audio format: widest that costs no rate
                        // against the S16LE fallback (see PipeWireBestFormatForRate).
                        $unresolvedFmt = 'S16LE';
                        if (preg_match('/FORMAT[^:]*:\s+(.+)/i', $testOutput, $fmtM)) {
                            $fmtProbePath = ($needsSysdefault ? 'sysdefault:' : 'hw:') . $cardId;
                            $unresolvedFmt = PipeWireBestFormatForRate($fmtM[1], $fmtProbePath, 44100, $unresolvedMaxCh);
                        }
                        $customAlsaAdaptersForUnresolved[$cardId] = array(
                            'nodeName' => $adapterName,
                            'channels' => $unresolvedMaxCh,
                            'rate' => 0,
                            'format' => $unresolvedFmt,
                            'needsSysdefault' => $needsSysdefault,
                        );
                    }
                } else {
                    $unresolvedCards[] = $cardId . " (card $cardNum — device cannot be opened)";
                }
            } else {
                $unresolvedCards[] = $cardId . " (ALSA card not present)";
            }
        }
    }

    if (!empty($unresolvedCards)) {
        $conf .= "# WARNING: Could not find PipeWire sinks for: " . implode(', ', $unresolvedCards) . "\n";
        $conf .= "# These cards will be skipped from combine groups.\n\n";
    }

    // ---------------------------------------------------------------
    // Phase 0: Generate custom ALSA adapter nodes for members that
    // need more channels than the default WirePlumber/FPP-boot nodes
    // provide (typically 2ch stereo).  These adapters open the ALSA
    // device with the correct channel count so all physical outputs
    // are driven.  The filter-chain playback then targets our custom
    // adapter instead of the default stereo node.
    // ---------------------------------------------------------------
    $customAlsaAdapters = array(); // cardId -> array('nodeName','channels','rate','periodSize','format')

    // Which cards share a group with another sink, which decides their USB
    // headroom below.  KEEP IN SYNC with pipewireGroupSizeByCard() in
    // src/boot/FPPINIT_Audio.cpp, which makes the same call for the boot-time
    // adapters in 95-fpp-alsa-sink.conf; that function's comment carries the
    // reasoning and the measurements.  Built up front rather than inside the
    // member loop because a card can appear in more than one group and sharing
    // any of them is enough.
    $cardSharesGroup = array();
    foreach ($groups as $group) {
        if (!isset($group['enabled']) || !$group['enabled'])
            continue;
        if (!isset($group['members']) || count($group['members']) < 2)
            continue;
        foreach ($group['members'] as $member) {
            if (!empty($member['cardId']))
                $cardSharesGroup[$member['cardId']] = true;
        }
    }

    foreach ($groups as $group) {
        if (!isset($group['enabled']) || !$group['enabled'])
            continue;
        if (!isset($group['members']) || empty($group['members']))
            continue;
        foreach ($group['members'] as $member) {
            $memberCh = isset($member['channels']) ? intval($member['channels']) : 2;
            $cid = isset($member['cardId']) ? $member['cardId'] : '';
            if (empty($cid))
                continue;
            $memberRate = isset($member['sampleRate']) ? intval($member['sampleRate']) : 0;
            $memberPeriod = isset($member['periodSize']) ? intval($member['periodSize']) : 0;
            // Skip AES67 virtual sinks — they don't use ALSA adapters
            if (strpos($cid, 'aes67_') === 0)
                continue;
            if (!isset($cardNodeMap[$cid]))
                continue;
            // If the resolved target is an fpp_alsa_* adapter name that does
            // not exist as a real PipeWire sink, we MUST create that adapter
            // node — otherwise the filter-chain / combine-stream playback
            // targets a non-existent node and the chain is never linked to
            // the hardware (silent output).  This happens for plain 2ch
            // members whose cardId resolved via the stored-nodeTarget
            // fallback (Priority 4) instead of a live WirePlumber sink.
            $resolvedTarget = isset($cardNodeMap[$cid]) ? $cardNodeMap[$cid] : '';
            // Judged against the boot conf, not the live graph: see
            // $bootAdapterChannels above for why live state cannot answer this.
            $targetIsMissingFppAdapter = (strpos($resolvedTarget, 'fpp_alsa_') === 0)
                && !isset($bootAdapterChannels[$resolvedTarget]);
            // If an fpp_alsa_* boot-time adapter already exists with enough channels,
            // don't create a duplicate — the boot-time node already covers this card.
            $existingAdapterChannels = isset($bootAdapterChannels[$resolvedTarget])
                ? $bootAdapterChannels[$resolvedTarget] : 0;
            $bootAdapterSufficient = ($existingAdapterChannels >= $memberCh);
            // Need a custom adapter if channels >2 (and not already covered by boot node),
            // explicit rate/period override, or the config references an fpp_alsa_* node
            // that nothing else creates.
            $needsCustom = (($memberCh > 2 && !$bootAdapterSufficient) || $memberRate > 0 || $memberPeriod > 0
                || $targetIsMissingFppAdapter);
            if (!$needsCustom)
                continue;
            // Verify ALSA device is still present (may have been unplugged)
            if (ResolveCardIdToNumber($cid) < 0)
                continue;
            // Track max channels needed per card (same card in multiple groups)
            if (!isset($customAlsaAdapters[$cid]) || $memberCh > $customAlsaAdapters[$cid]['channels']) {
                $cidNorm = preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($cid));
                // Detect best audio format from ALSA HW params
                $adapterFmt = 'S16LE';
                $adapterNeedsSysdefault = false;
                $cidSafe = preg_match('/^[a-zA-Z0-9_]+$/', $cid) ? $cid : strval(ResolveCardIdToNumber($cid));
                if (!empty($cidSafe)) {
                    // A card PipeWire already holds cannot be opened, so this
                    // falls back to /proc, and $fmtFromLiveDevice says so.
                    $fmtFromLiveDevice = false;
                    $fmtOut = PipeWireCardHwParams($cidSafe, ResolveCardIdToNumber($cid), $fmtFromLiveDevice);
                    // If hw: only exposes IEC958 (e.g. Pi Zero 2 W HDMI with
                    // KMS), fall back to sysdefault: for PCM format conversion.
                    // Using sysdefault: instead of plughw: avoids PipeWire's SPA
                    // ALSA plugin crashing when it probes for a passthrough
                    // variant by appending "p" to the device path.
                    if ($fmtOut && strpos($fmtOut, 'IEC958_SUBFRAME_LE') !== false
                        && strpos($fmtOut, 'S16_LE') === false && strpos($fmtOut, 'S32_LE') === false) {
                        $sysFmtOut = shell_exec("timeout 2 aplay -D sysdefault:" . escapeshellarg($cidSafe) . " --dump-hw-params /dev/zero 2>&1 | head -40");
                        if ($sysFmtOut && (strpos($sysFmtOut, 'S16_LE') !== false || strpos($sysFmtOut, 'S32_LE') !== false)) {
                            $fmtOut = $sysFmtOut;
                            $adapterNeedsSysdefault = true;
                        }
                    }
                    if ($fmtOut && $fmtFromLiveDevice && isset($prevAdapters['fpp_alsa_' . $cidNorm])) {
                        // Busy card, and we already know what the running graph
                        // was built with.  Neither the format nor the hw: vs
                        // sysdefault: choice can be re-derived from /proc, so
                        // reuse both rather than letting them flip.  See
                        // $prevAdapters above.
                        $prev = $prevAdapters['fpp_alsa_' . $cidNorm];
                        $adapterNeedsSysdefault = (strpos($prev['path'], 'sysdefault:') === 0);
                        $adapterFmt = $prev['format'];
                    } elseif ($fmtOut && $fmtFromLiveDevice) {
                        // The single format in /proc is not an advertisement, it
                        // is what the hardware is running right now.  Re-probing
                        // it would only reopen a device we already know is busy,
                        // get EBUSY, and (by the bias-to-safe rule) demote a
                        // working S32 card to S16LE.  Take the live format.
                        if (preg_match('/FORMAT[^:]*:\s+(\S+)/i', $fmtOut, $fmtM)) {
                            $pwNames = array('S32_LE' => 'S32LE', 'S24_LE' => 'S24_32LE',
                                'S24_3LE' => 'S24LE', 'S16_LE' => 'S16LE');
                            $adapterFmt = isset($pwNames[$fmtM[1]]) ? $pwNames[$fmtM[1]] : 'S16LE';
                        }
                    } elseif ($fmtOut && preg_match('/FORMAT[^:]*:\s+(.+)/i', $fmtOut, $fmtM)) {
                        $fmtProbePath = ($adapterNeedsSysdefault ? 'sysdefault:' : 'hw:') . $cidSafe;
                        $adapterFmt = PipeWireBestFormatForRate($fmtM[1], $fmtProbePath, $memberRate, $memberCh);
                    }
                }
                $customAlsaAdapters[$cid] = array(
                    'nodeName' => 'fpp_alsa_' . $cidNorm,
                    'channels' => $memberCh,
                    'rate' => $memberRate,
                    'periodSize' => $memberPeriod,
                    'format' => $adapterFmt,
                    'needsSysdefault' => $adapterNeedsSysdefault,
                );
            } else {
                // Card already tracked — merge per-card overrides (first non-zero wins)
                if ($memberRate > 0 && $customAlsaAdapters[$cid]['rate'] == 0) {
                    $customAlsaAdapters[$cid]['rate'] = $memberRate;
                }
                if ($memberPeriod > 0 && $customAlsaAdapters[$cid]['periodSize'] == 0) {
                    $customAlsaAdapters[$cid]['periodSize'] = $memberPeriod;
                }
            }
        }
    }

    // Merge adapters for unresolved cards (no PipeWire sink) into the
    // custom adapter list.  Multi-channel adapters take priority — if a card
    // already has a multi-channel adapter, don't downgrade to 2ch.
    foreach ($customAlsaAdaptersForUnresolved as $cid => $info) {
        if (!isset($customAlsaAdapters[$cid])) {
            $customAlsaAdapters[$cid] = $info;
        }
    }

    if (!empty($customAlsaAdapters)) {
        // ── Per-device sample rate resolution ──────────────────────────────
        // Priority (highest to lowest):
        //   1. Rate already negotiated by WirePlumber for that card (from pw-dump)
        //   2. Rate the card really runs, found by opening it (QueryAlsaCardBestRate)
        //   3. Global FPP AudioFormat setting as last-resort fallback
        //
        // PipeWire's allowed-rates = [ 44100 48000 96000 ] means the graph
        // clock can run at any of these.  We use the same list as candidates.
        $allowedRates = array(44100, 48000, 96000);
        $alsaRate = AudioFormatSettingRate(isset($settings['AudioFormat']) ? $settings['AudioFormat'] : 0);
        if ($alsaRate <= 0) {
            $alsaRate = 44100; // Default
        }

        $conf .= "# Custom FPP ALSA adapter nodes\n";
        $conf .= "# These provide sinks for cards with no WirePlumber node or needing extra channels\n";
        $conf .= "context.objects = [\n";
        foreach ($customAlsaAdapters as $cid => $info) {
            // Verify ALSA device is physically present before creating adapter.
            // A missing device causes PipeWire to crash fatally on startup.
            if (ResolveCardIdToNumber($cid) < 0) {
                $conf .= "  # SKIPPED: $cid — ALSA card not present (device unplugged?)\n";
                unset($cardNodeMap[$cid]);
                continue;
            }
            $posStr = isset($channelPositions[$info['channels']]) ? $channelPositions[$info['channels']] : "[ FL FR ]";
            $cardLabel = $cid;
            $conf .= "  { factory = adapter\n";
            $conf .= "    args = {\n";
            $conf .= "      factory.name = api.alsa.pcm.sink\n";
            $conf .= "      node.name = \"" . $info['nodeName'] . "\"\n";
            // Read USB product name for consistent description
            $cardNumForDesc = ResolveCardIdToNumber($cid);
            $productNameForDesc = $cid;
            if ($cardNumForDesc >= 0) {
                $sysfsProduct = @file_get_contents("/sys/class/sound/card$cardNumForDesc/device/product");
                if ($sysfsProduct !== false && !empty(trim($sysfsProduct))) {
                    $productNameForDesc = trim($sysfsProduct);
                }
            }
            $descStr = $productNameForDesc . " (" . $cid . ")";
            if ($info['channels'] > 2) {
                $descStr .= " " . $info['channels'] . "ch";
            }
            $conf .= "      node.description = \"$descStr\"\n";
            $conf .= "      media.class = \"Audio/Sink\"\n";
            $alsaPrefix = (!empty($info['needsSysdefault'])) ? 'sysdefault' : 'hw';
            $conf .= "      api.alsa.path = \"$alsaPrefix:$cid\"\n";
            $adapterPeriod = isset($info['periodSize']) && $info['periodSize'] > 0 ? intval($info['periodSize']) : 1024;
            $conf .= "      api.alsa.period-size = $adapterPeriod\n";
            // A USB card's oscillator is its own, so when it shares a driver
            // graph with another sink it may end up following that sink's clock
            // and needs headroom for the adaptive resampler to absorb the drift.
            // Alone in its group it *is* the graph driver and the extra frames
            // are latency bought for nothing.  See pipewireGroupSizeByCard() in
            // src/boot/FPPINIT_Audio.cpp for the reasoning and the measurements;
            // these values must match kUsbHeadroom* there.
            $cardNum = ResolveCardIdToNumber($cid);
            $isUsb = false;
            if ($cardNum >= 0) {
                $driverLink = @readlink("/sys/class/sound/card$cardNum/device/driver");
                $isUsb = ($driverLink !== false && str_contains(basename($driverLink), 'usb'));
            }
            $adapterHeadroom = 256;
            if ($isUsb)
                $adapterHeadroom = !empty($cardSharesGroup[$cid]) ? 4096 : 1024;
            $conf .= "      api.alsa.headroom = $adapterHeadroom\n";
            $adapterFormat = isset($info['format']) ? $info['format'] : 'S16LE';
            $conf .= "      audio.format = \"$adapterFormat\"\n";
            $adapterRate = isset($info['rate']) && $info['rate'] > 0 ? intval($info['rate']) : 0;
            if ($adapterRate == 0) {
                // Fall back to auto-detection: WirePlumber negotiated rate, then ALSA HW query, then global setting
                if (isset($sinkCardRateMap[$cid])) {
                    $adapterRate = $sinkCardRateMap[$cid];
                } else {
                    $adapterRate = QueryAlsaCardBestRate($cid, $allowedRates, $alsaRate);
                }
            }
            $conf .= "      audio.rate = " . $adapterRate . "\n";
            $conf .= "      audio.channels = " . $info['channels'] . "\n";
            $conf .= "      audio.position = $posStr\n";
            $conf .= "    }\n";
            $conf .= "    " . PW_NOFAIL_FLAG . "\n";
            $conf .= "  }\n";
            // Override cardNodeMap so filter-chain targets our multi-channel adapter
            $cardNodeMap[$cid] = $info['nodeName'];
        }
        $conf .= "]\n\n";
    }

    // Create modules array: filter-chain modules first, then combine-stream
    $conf .= "context.modules = [\n";

    // ---------------------------------------------------------------
    // Phase 1: Generate filter-chain modules for members that need
    // EQ processing and/or delay compensation.
    // These must load before combine-stream so their virtual sinks
    // exist when combine-stream scans for matching nodes.
    //
    // Three cases per member:
    //   a) EQ only         → filter-chain with biquad nodes
    //   b) Delay only      → filter-chain with delay nodes
    //   c) EQ + Delay      → single filter-chain: delay → EQ chain
    // ---------------------------------------------------------------
    $filterNodeMap = array();  // "groupId_cardId" -> filter virtual sink node name
    $channelLabels = array("l", "r", "c", "lfe", "rl", "rr", "sl", "sr");

    foreach ($groups as $group) {
        if (!isset($group['enabled']) || !$group['enabled'])
            continue;
        if (!isset($group['members']) || empty($group['members']))
            continue;

        $groupId = isset($group['id']) ? intval($group['id']) : 0;

        foreach ($group['members'] as $member) {
            $cardId = isset($member['cardId']) ? $member['cardId'] : '';
            if (empty($cardId) || !isset($cardNodeMap[$cardId]))
                continue;

            $hasEQ = isset($member['eq']['enabled']) && $member['eq']['enabled']
                && isset($member['eq']['bands']) && !empty($member['eq']['bands']);
            $delayMs = isset($member['delayMs']) ? floatval($member['delayMs']) : 0;
            // Always create delay nodes so real-time adjustment is possible during calibration
            $hasDelay = true;

            $memberChannels = isset($member['channels']) ? intval($member['channels']) : 2;
            $numCh = min($memberChannels, count($channelLabels));
            $positions = isset($channelPositionArrays[$memberChannels]) ? $channelPositionArrays[$memberChannels] : $channelPositionArrays[2];
            $posStr = "[ " . implode(" ", $positions) . " ]";

            $realNodeName = $cardNodeMap[$cardId];
            $cardIdNorm = preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($cardId));
            // Use "fpp_fx_" prefix for the unified filter-chain node name
            $fxNodeName = "fpp_fx_g" . $groupId . "_" . $cardIdNorm;
            $fxOutName = $fxNodeName . "_out";
            $fxKey = $groupId . "_" . $cardId;

            // Build description
            $cardLabel = isset($member['cardName']) ? $member['cardName'] : $cardId;
            $fxParts = array();
            if ($hasDelay)
                $fxParts[] = "Delay";
            if ($hasEQ)
                $fxParts[] = "EQ";
            $fxDesc = implode("+", $fxParts) . ": " . $cardLabel;

            $conf .= "  # Filter chain (" . implode("+", $fxParts) . ") for: $cardLabel (Group $groupId)\n";
            $conf .= "  { name = libpipewire-module-filter-chain\n";
            $conf .= "    args = {\n";
            $conf .= "      node.description = \"$fxDesc\"\n";
            $conf .= "      filter.graph = {\n";
            $conf .= "        nodes = [\n";

            // --- Delay nodes (one per channel) ---
            if ($hasDelay) {
                $delaySec = $delayMs / 1000.0;
                $maxDelay = max(5.0, $delaySec * 1.5);
                for ($ch = 0; $ch < $numCh; $ch++) {
                    $chLabel = $channelLabels[$ch];
                    $conf .= "          { type = builtin label = delay name = delay_{$chLabel} config = { \"max-delay\" = $maxDelay } control = { \"Delay (s)\" = $delaySec } }\n";
                }
            }

            // --- EQ nodes (one per channel x band) ---
            if ($hasEQ) {
                $bands = array_values((array) $member['eq']['bands']); // links assume indices 0..n-1
                for ($ch = 0; $ch < $numCh; $ch++) {
                    $chLabel = $channelLabels[$ch];
                    foreach ($bands as $bi => $band) {
                        $type = isset($band['type']) ? $band['type'] : 'bq_peaking';
                        if (!in_array($type, PW_EQ_BAND_TYPES, true))
                            $type = 'bq_peaking';
                        $freq = floatval(isset($band['freq']) ? $band['freq'] : 1000);
                        $gain = floatval(isset($band['gain']) ? $band['gain'] : 0);
                        $q = floatval(isset($band['q']) ? $band['q'] : 1.0);
                        $conf .= "          { type = builtin label = $type name = eq_{$chLabel}_{$bi} control = { \"Freq\" = $freq \"Q\" = $q \"Gain\" = $gain } }\n";
                    }
                }
            }

            $conf .= "        ]\n";

            // --- Links: chain delay → EQ in series for each channel ---
            $conf .= "        links = [\n";
            for ($ch = 0; $ch < $numCh; $ch++) {
                $chLabel = $channelLabels[$ch];

                if ($hasDelay && $hasEQ) {
                    // Link delay output → first EQ band input
                    $conf .= "          { output = \"delay_{$chLabel}:Out\" input = \"eq_{$chLabel}_0:In\" }\n";
                }

                if ($hasEQ) {
                    $bands = array_values((array) $member['eq']['bands']); // links assume indices 0..n-1
                    // Chain EQ bands in series
                    for ($bi = 1; $bi < count($bands); $bi++) {
                        $prevBi = $bi - 1;
                        $conf .= "          { output = \"eq_{$chLabel}_{$prevBi}:Out\" input = \"eq_{$chLabel}_{$bi}:In\" }\n";
                    }
                }
            }
            $conf .= "        ]\n";

            // --- Inputs: first node of each channel's chain ---
            $conf .= "        inputs = [";
            for ($ch = 0; $ch < $numCh; $ch++) {
                $chLabel = $channelLabels[$ch];
                if ($hasDelay) {
                    $conf .= " \"delay_{$chLabel}:In\"";
                } else {
                    $conf .= " \"eq_{$chLabel}_0:In\"";
                }
            }
            $conf .= " ]\n";

            // --- Outputs: last node of each channel's chain ---
            $conf .= "        outputs = [";
            for ($ch = 0; $ch < $numCh; $ch++) {
                $chLabel = $channelLabels[$ch];
                if ($hasEQ) {
                    $lastBi = count($member['eq']['bands']) - 1;
                    $conf .= " \"eq_{$chLabel}_{$lastBi}:Out\"";
                } else {
                    $conf .= " \"delay_{$chLabel}:Out\"";
                }
            }
            $conf .= " ]\n";

            $conf .= "      }\n"; // filter.graph

            // Capture props (virtual sink that combine-stream will match)
            $conf .= "      capture.props = {\n";
            $conf .= "        node.name = \"$fxNodeName\"\n";
            $conf .= "        media.class = Audio/Sink\n";
            $conf .= "        audio.channels = $numCh\n";
            $conf .= "        audio.position = $posStr\n";
            $conf .= "";
            $conf .= "      }\n";

            // Playback props (output to real sink)
            $conf .= "      playback.props = {\n";
            $conf .= "        node.name = \"$fxOutName\"\n";
            $conf .= "        node.target = \"$realNodeName\"\n";
            $conf .= $passiveLine;
            $conf .= "        stream.dont-remix = true\n";
            $conf .= "        audio.channels = $numCh\n";
            $conf .= "        audio.position = $posStr\n";
            $conf .= "";
            $conf .= "      }\n";

            $conf .= "    }\n"; // args
            $conf .= "  }\n";

            $filterNodeMap[$fxKey] = $fxNodeName;
        }
    }

    // Backward compat: $eqNodeMap is now $filterNodeMap
    $eqNodeMap = $filterNodeMap;

    // ---------------------------------------------------------------
    // Phase 2: Generate combine-stream modules for each group
    // ---------------------------------------------------------------
    foreach ($groups as $group) {
        if (!isset($group['enabled']) || !$group['enabled'])
            continue;
        if (!isset($group['members']) || empty($group['members']))
            continue;

        $groupName = isset($group['name']) ? $group['name'] : "Group";
        $nodeName = "fpp_group_" . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($groupName));
        $groupChannels = isset($group['channels']) ? intval($group['channels']) : 2;
        $groupPos = isset($channelPositions[$groupChannels]) ? $channelPositions[$groupChannels] : "[ FL FR ]";
        $latencyCompensate = (isset($group['latencyCompensate']) && $group['latencyCompensate']) ? "true" : "false";
        $groupId = isset($group['id']) ? intval($group['id']) : 0;

        // Check if this group has at least one resolvable member
        $hasMembers = false;
        foreach ($group['members'] as $member) {
            $cardId = isset($member['cardId']) ? $member['cardId'] : '';
            if (!empty($cardId) && isset($cardNodeMap[$cardId])) {
                $hasMembers = true;
                break;
            }
        }
        if (!$hasMembers)
            continue;

        $conf .= "  { name = libpipewire-module-combine-stream\n";
        $conf .= "    args = {\n";
        $conf .= "      combine.mode = sink\n";
        $conf .= "      node.name = \"$nodeName\"\n";
        $conf .= "      node.description = \"$groupName\"\n";
        $conf .= "      combine.latency-compensate = $latencyCompensate\n";
        $conf .= "      combine.props = {\n";
        $conf .= "        audio.position = $groupPos\n";
        // Outranks every other sink so WirePlumber picks fppd's sink as the
        // default itself when it has no stored choice, and a plugin's player
        // (anything naming no target) plays where show audio does (#3063).
        // Only Simple mode marks a group activeGroup; Advanced mode's target is
        // often an input group's bus, so it relies on the stored default.
        if (!empty($group['activeGroup'])) {
            $conf .= "        priority.session = " . FPPD_SINK_SESSION_PRIORITY . "\n";
        }
        $conf .= "      }\n";
        $conf .= "      stream.props = {\n";
        $conf .= $passiveLine;
        $conf .= "        stream.dont-remix = true\n";
        $conf .= "      }\n";
        $conf .= "      stream.rules = [\n";

        foreach ($group['members'] as $member) {
            $cardId = isset($member['cardId']) ? $member['cardId'] : '';
            if (empty($cardId) || !isset($cardNodeMap[$cardId]))
                continue;

            // Use EQ virtual sink if filter-chain was generated for this member
            $eqKey = $groupId . "_" . $cardId;
            if (isset($eqNodeMap[$eqKey])) {
                $memberNodeName = $eqNodeMap[$eqKey];
            } else {
                $memberNodeName = $cardNodeMap[$cardId];
            }

            // Channel mapping for this member within the group.
            //
            // combine-stream pairs combine.audio.position[i] with
            // audio.position[i] positionally, matching the former against the
            // group's channel labels.  Two failure modes must be filtered out
            // here (issue #2620):
            //   - "" (the UI's "-- None --"): an empty token silently vanishes
            //     when PipeWire parses the array, shifting every later
            //     channel's mapping by one.
            //   - a label not present in the group's layout (stale mapping
            //     after the group's channel count was reduced): combine-stream
            //     falls back to SAME-INDEX routing, scrambling the mapping
            //     instead of muting the channel.
            // Dropping the pair from BOTH arrays leaves that card channel with
            // no stream channel bearing its label, which plays silence.
            $memberChannels = isset($member['channels']) ? intval($member['channels']) : 2;
            $memberPos = isset($channelPositions[$memberChannels]) ? $channelPositions[$memberChannels] : "[ FL FR ]";
            $memberPosList = isset($channelPositionArrays[$memberChannels]) ? $channelPositionArrays[$memberChannels] : $channelPositionArrays[2];
            $groupPosList = isset($channelPositionArrays[$groupChannels]) ? $channelPositionArrays[$groupChannels] : $channelPositionArrays[2];

            $mappingProvided = isset($member['channelMapping']) && !empty($member['channelMapping'])
                && isset($member['channelMapping']['cardChannels'])
                && isset($member['channelMapping']['groupChannels']);
            if ($mappingProvided) {
                $mapCard = $member['channelMapping']['cardChannels'];
                $mapGroup = $member['channelMapping']['groupChannels'];
            } else {
                // Identity mapping — same filter applies so member channels
                // without a matching group label go silent rather than being
                // index-scrambled (e.g. an 8ch card in a stereo group).
                $mapCard = $memberPosList;
                $mapGroup = $memberPosList;
            }
            $validCard = array();
            $validGroup = array();
            $pairCount = min(count($mapCard), count($mapGroup));
            for ($pi = 0; $pi < $pairCount; $pi++) {
                $gLabel = trim(strval($mapGroup[$pi]));
                if ($gLabel === '' || !in_array($gLabel, $groupPosList))
                    continue;
                // Written unquoted into audio.position; position names are
                // plain words (FL, AUX3), so anything else is dropped.
                $cLabel = PwConfToken($mapCard[$pi], '');
                if ($cLabel === '')
                    continue;
                $validCard[] = $cLabel;
                $validGroup[] = $gLabel;
            }
            if (!empty($validCard)) {
                $combinePos = "[ " . implode(" ", $validGroup) . " ]";
                $streamPos = "[ " . implode(" ", $validCard) . " ]";
            } elseif ($mappingProvided) {
                // Every channel mapped to None — the member is intentionally
                // silent; don't create a stream for it at all.
                $conf .= "        # Member $memberNodeName skipped — all channels mapped to None\n";
                continue;
            } else {
                $combinePos = $memberPos;
                $streamPos = $memberPos;
            }

            $conf .= "        { matches = [\n";
            $conf .= "            { media.class = \"Audio/Sink\"\n";
            $conf .= "              node.name = \"$memberNodeName\"\n";
            $conf .= "            }\n";
            $conf .= "          ]\n";
            $conf .= "          actions = {\n";
            $conf .= "            create-stream = {\n";
            $conf .= "              node.target = \"$memberNodeName\"\n";
            $conf .= "              combine.audio.position = $combinePos\n";
            $conf .= "              audio.position = $streamPos\n";
            $conf .= "            }\n";
            $conf .= "          }\n";
            $conf .= "        }\n";
        }

        $conf .= "      ]\n";
        $conf .= "    }\n";
        $conf .= "  }\n";
    }

    $conf .= "]\n";

    if ($returnCardMap) {
        return array('conf' => $conf, 'cardNodeMap' => $cardNodeMap);
    }
    return $conf;
}

/////////////////////////////////////////////////////////////////////////////
// RestorePipeWireGroupVolumes
// Apply per-group and per-member volume levels from the audio groups JSON
// to the running PipeWire sinks via pactl, then the input groups' levels
// (RestorePipeWireInputGroupVolumes()): a restart rebuilds those nodes at full
// level too.  Call after PipeWire restart.
function RestorePipeWireGroupVolumes($groups = null)
{
    global $SUDO, $settings;

    if ($groups === null) {
        // Match the running graph, not whichever file happens to exist.  Simple
        // mode's groups are in pipewire-audio-groups-simple.json and its single
        // group is "Default" (node fpp_group_default); the advanced file holds a
        // different set under different names, so reading it in Simple mode
        // pactl'd nodes that do not exist and restored nothing.  Kept in sync
        // with restorePipeWireVolumes() in FPPINIT_Audio.cpp.
        $backend = isset($settings['MediaBackend']) ? strtolower($settings['MediaBackend']) : 'pipewire-simple';
        $configFile = $settings['mediaDirectory'] . "/config/" .
            ($backend === 'pipewire-simple' ? "pipewire-audio-groups-simple.json" : "pipewire-audio-groups.json");
        $data = file_exists($configFile) ? json_decode(file_get_contents($configFile), true) : null;
        $groups = is_array($data) && isset($data['groups']) && is_array($data['groups']) ? $data['groups'] : array();
    }

    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp PULSE_RUNTIME_PATH=/run/pipewire-fpp/pulse";

    foreach ($groups as $group) {
        if (!isset($group['enabled']) || !$group['enabled'])
            continue;
        if (!isset($group['members']) || empty($group['members']))
            continue;

        $groupName = isset($group['name']) ? $group['name'] : 'Group';
        $groupNodeName = 'fpp_group_' . preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($groupName));
        $groupId = isset($group['id']) ? intval($group['id']) : 0;

        // Set group master volume
        $groupVol = isset($group['volume']) ? intval($group['volume']) : 100;
        exec($SUDO . " " . $env . " pactl set-sink-volume " . escapeshellarg($groupNodeName) . " {$groupVol}% 2>/dev/null");

        // Set per-member volumes on the filter-chain sink nodes.
        // Also set the underlying WirePlumber-managed node to 100% when the
        // member targets one (e.g. HDMI outputs like
        // alsa_output.platform-*.hdmi.*).  WirePlumber initialises these at
        // ~40% which would silently attenuate HDMI audio.  FPP-owned nodes
        // (fpp_alsa_*, aes67_*) are already created at full volume and are
        // not touched.
        foreach ($group['members'] as $member) {
            $cardId = isset($member['cardId']) ? $member['cardId'] : '';
            if (empty($cardId))
                continue;
            $memberVol = isset($member['volume']) ? intval($member['volume']) : 100;
            $cardIdNorm = preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($cardId));
            $fxNodeName = 'fpp_fx_g' . $groupId . '_' . $cardIdNorm;
            exec($SUDO . " " . $env . " pactl set-sink-volume " . escapeshellarg($fxNodeName) . " {$memberVol}% 2>/dev/null");

            // Restore underlying WirePlumber-managed sink to 100% so it does
            // not silently attenuate the audio delivered by the filter chain.
            $nodeTarget = isset($member['nodeTarget']) ? $member['nodeTarget'] : '';
            if (!empty($nodeTarget)
                && strpos($nodeTarget, 'fpp_') !== 0
                && strpos($nodeTarget, 'aes67_') !== 0) {
                exec($SUDO . " " . $env . " pactl set-sink-volume " . escapeshellarg($nodeTarget) . " 100% 2>/dev/null");
            }
        }
    }

    // A missing or unreadable groups file is not a reason to skip the mix
    // buses: they live in their own file and come up just as loud.  As
    // restorePipeWireVolumes() in FPPINIT_Audio.cpp does.
    RestorePipeWireInputGroupVolumes();
}

/////////////////////////////////////////////////////////////////////////////
//  AES67 MULTI-INSTANCE API
/////////////////////////////////////////////////////////////////////////////

// GET /api/pipewire/aes67/instances
function GetAES67Instances()
{
    global $settings;
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-aes67-instances.json";
    if (file_exists($configFile)) {
        $data = json_decode(file_get_contents($configFile), true);
        if ($data !== null) {
            return json($data);
        }
    }
    return json(array("instances" => array(), "ptpEnabled" => true, "ptpInterface" => "",
        "ptpDomain" => 0, "ptpRole" => "auto"));
}

// POST /api/pipewire/aes67/instances
function SaveAES67Instances()
{
    global $settings;
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-aes67-instances.json";

    $data = file_get_contents('php://input');
    $parsed = json_decode($data, true);
    if ($parsed === null) {
        http_response_code(400);
        return json(array("status" => "ERROR", "message" => "Invalid JSON"));
    }
    // Validate structure
    if (!isset($parsed['instances']) || !is_array($parsed['instances'])) {
        http_response_code(400);
        return json(array("status" => "ERROR", "message" => "Missing instances array"));
    }

    // Global PTP settings.  fppd clamps these too, but rejecting here means
    // the user gets told rather than silently having the value changed.
    if (!isset($parsed['ptpEnabled']))
        $parsed['ptpEnabled'] = true;
    if (!isset($parsed['ptpInterface']))
        $parsed['ptpInterface'] = "";
    if (!isset($parsed['ptpDomain'])) {
        $parsed['ptpDomain'] = 0;
    } else {
        $domain = intval($parsed['ptpDomain']);
        if ($domain < 0 || $domain > 127) {
            http_response_code(400);
            return json(array("status" => "ERROR",
                "message" => "PTP domain must be between 0 and 127"));
        }
        $parsed['ptpDomain'] = $domain;
    }
    if (!isset($parsed['ptpRole'])) {
        $parsed['ptpRole'] = "auto";
    } else if (!in_array($parsed['ptpRole'], array("auto", "follower", "master"))) {
        http_response_code(400);
        return json(array("status" => "ERROR",
            "message" => "PTP role must be auto, follower or master"));
    }
    // Validate each instance
    $nextId = 1;
    foreach ($parsed['instances'] as &$inst) {
        if (!isset($inst['id'])) {
            $inst['id'] = $nextId;
        }
        if ($inst['id'] >= $nextId)
            $nextId = $inst['id'] + 1;
        if (empty($inst['name']))
            $inst['name'] = 'AES67 Instance ' . $inst['id'];
        if (empty($inst['mode']))
            $inst['mode'] = 'send';
        if (empty($inst['multicastIP']))
            $inst['multicastIP'] = '239.69.0.' . $inst['id'];
        if (empty($inst['port']))
            $inst['port'] = 5004;
        if (empty($inst['channels']))
            $inst['channels'] = 2;
        if (empty($inst['sessionName']))
            $inst['sessionName'] = $inst['name'];
        // AES67::DEFAULT_PTIME_MS -- what fppd uses for an instance with no
        // ptime, and what the page offers as the default.
        if (!isset($inst['ptime']))
            $inst['ptime'] = 1;
        if (!isset($inst['latency']))
            $inst['latency'] = 10;
        if (!isset($inst['sapEnabled']))
            $inst['sapEnabled'] = true;
        if (!isset($inst['enabled']))
            $inst['enabled'] = true;
    }
    unset($inst);

    file_put_contents($configFile, json_encode($parsed, JSON_PRETTY_PRINT));
    return json(array("status" => "OK"));
}

// POST /api/pipewire/aes67/apply
// Rebuild the audio group graph if an AES67/Opus RTP change has altered it.
//
// A group member targets a network sender by a node name derived from the
// instance -- aes67_<slug of instance name>_send.  Enabling, disabling or
// renaming an instance therefore changes what the group config must contain,
// and GeneratePipeWireGroupsConfig() drops a member whose instance is disabled
// ("# WARNING: Could not find PipeWire sinks for: aes67_1").
//
// Applying the instance without rebuilding leaves those two disagreeing: the
// group config still names a node fppd no longer creates, or no longer names
// one it does.  A user enabling or renaming a stream has no way to know they
// must also re-apply the audio groups, so do it here.
//
// fppd no longer tries to start a sender nothing feeds -- it checks the
// generated group config first and holds the stream idle instead (see
// PipeWireGraphFeedsNode in PipeWireGraphConfig.cpp).  That is what keeps an
// apply quick while an instance is still being set up: the pipeline blocked 30
// seconds per unfed instance before failing with "audio send stream failed to
// start", which a brand new instance always hit, because it cannot be added to
// a group until it has been saved.  The rebuild below is still what starts the
// stream for real once it has a group.
//
// The same goes for a receive instance and the input groups that take it as a
// member -- see InputGroupsConfigChanged().
//
// Generation is pure, so compare first and only pay for the rebuild (which
// restarts the PipeWire stack and fppd) when the graph actually changes.
// Editing an already-wired instance's bitrate, ptime or multicast address does
// not alter the group config and so does not restart anything.
//
// Returns true if the graph was rebuilt, in which case fppd has been restarted
// and will apply the instance config itself as it initialises.
function RebuildAudioGraphForSenderChange()
{
    global $settings;

    $groupsFile = $settings['mediaDirectory'] . "/config/pipewire-audio-groups.json";
    if (!file_exists($groupsFile)) {
        return false;
    }
    $gd = json_decode(file_get_contents($groupsFile), true);
    if (!is_array($gd) || empty($gd['groups'])) {
        return false;
    }

    ob_start();
    $gen = GeneratePipeWireGroupsConfig($gd['groups'], true);
    ob_end_clean();
    $newConf = is_array($gen) ? (isset($gen['conf']) ? $gen['conf'] : '') : $gen;
    if ($newConf === '') {
        return false;
    }

    $destConf = "/etc/pipewire/pipewire.conf.d/97-fpp-audio-groups.conf";
    $curConf = file_exists($destConf) ? file_get_contents($destConf) : '';
    if ($newConf === $curConf && !InputGroupsConfigChanged($gd['groups'])) {
        return false; // wiring unchanged -- nothing to restart
    }

    // Writes the conf, restarts the stack and brings fppd back on top of it,
    // preserving and resuming playback around the whole thing.  fppd coming back
    // is what starts the sender against the rebuilt graph.
    ob_start();
    ApplyPipeWireAudioGroups();
    ob_end_clean();
    return true;
}

// The receive side of the same coupling.  An AES67 or Opus RTP receive member of
// an input group targets aes67_<slug>_recv / opusrtp_<slug>_recv, so renaming,
// enabling, disabling or changing the mode of a receive instance changes the
// input-groups conf (96) while leaving the output-groups conf (97) alone.
// Compared the way ApplyPipeWireAudioGroups() regenerates it, which is what
// the rebuild runs, so a true here is a conf that rebuild will rewrite.
function InputGroupsConfigChanged($outputGroups)
{
    global $settings;

    $igFile = $settings['mediaDirectory'] . "/config/pipewire-input-groups.json";
    if (!file_exists($igFile)) {
        return false;
    }
    $igData = json_decode(file_get_contents($igFile), true);
    if (!is_array($igData) || !isset($igData['inputGroups']) || empty($igData['inputGroups'])) {
        return false;
    }
    ob_start();
    $igConf = GeneratePipeWireInputGroupsConfig($igData['inputGroups'], $outputGroups);
    ob_end_clean();
    return $igConf !== @file_get_contents("/etc/pipewire/pipewire.conf.d/96-fpp-input-groups.conf");
}

// Run an fppd command over fppd's own HTTP API and report what happened.
//
// The AES67/Opus RTP applies used to POST to http://localhost/api/command with
// a 10s timeout, which was wrong twice over.  That URL loops the request back
// through Apache into a second PHP worker just to reach fppd, when fppd serves
// the same commands directly on 32322 (as the rest of this file already does).
// And 10s is not enough: applying an AES67 config tears down the GStreamer
// pipelines and joins the SAP/PTP threads, each of which waits out a 1-2s
// socket timeout, so a real apply regularly runs longer than that -- longer
// still when it queues behind another apply on AES67Manager's mutex.
// file_get_contents() returns false on timeout exactly as it does when nothing
// is listening, so a slow but perfectly successful apply came back to the user
// as "Failed to signal fppd - is it running?".
//
// ignore_errors keeps the body of a non-2xx reply, so fppd's own error text
// (it answers 500 when a command fails) survives instead of collapsing to
// false and being reported as an unreachable daemon.
//
// Returns array(bool ok, string message).
function SignalFPPDCommand($command, $timeoutSeconds = 120)
{
    $url = 'http://localhost:32322/command/' . rawurlencode($command);
    $ctx = stream_context_create(array(
        'http' => array(
            'method' => 'POST',
            'header' => "Content-Type: application/json\r\n",
            'content' => '[]',
            'timeout' => $timeoutSeconds,
            'ignore_errors' => true
        )
    ));

    $body = @file_get_contents($url, false, $ctx);
    if ($body === false) {
        return array(false, "Could not reach fppd on port 32322, or '" . $command .
            "' did not finish within " . $timeoutSeconds . "s");
    }

    // file_get_contents() populates $http_response_header in this scope.
    $code = 0;
    if (isset($http_response_header) && is_array($http_response_header)) {
        foreach ($http_response_header as $hdr) {
            if (preg_match('#^HTTP/\S+\s+(\d+)#', $hdr, $m)) {
                $code = (int) $m[1];
            }
        }
    }
    if ($code >= 400) {
        return array(false, "fppd could not run '" . $command . "' (HTTP " . $code . "): " . trim($body));
    }

    return array(true, trim($body));
}

function ApplyAES67Instances()
{
    global $settings;

    // AES67 is managed by AES67Manager in fppd (GStreamer-based).
    // Signal fppd to reload AES67 config via the command API.
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-aes67-instances.json";

    if (!file_exists($configFile)) {
        // Signal cleanup
        SignalFPPDCommand('AES67 Cleanup');
        return json(array("status" => "OK", "message" => "No AES67 instances configured"));
    }

    // If this change alters which sender nodes the groups feed, the graph has to
    // be rebuilt first -- otherwise the send pipeline starts with nothing
    // connected to it and fails.  See RebuildAudioGraphForSenderChange().
    if (RebuildAudioGraphForSenderChange()) {
        return json(array(
            "status" => "OK",
            "message" => "AES67 configuration applied; audio graph rebuilt and FPPD restarted",
            // Same flag the audio/input group applies return, so callers can tell
            // the slow path (stack restarted underneath them) from the cheap one.
            "restartRequired" => true
        ));
    }

    // Signal fppd to apply config
    list($ok, $msg) = SignalFPPDCommand('AES67 Apply');
    if (!$ok) {
        return json(array("status" => "ERROR", "message" => $msg));
    }

    return json(array(
        "status" => "OK",
        "message" => "AES67 configuration applied via GStreamer"
    ));
}

// GET /api/pipewire/aes67/status
function GetAES67Status()
{
    // Query AES67Manager in fppd for pipeline and PTP status
    $result = @file_get_contents('http://localhost:32322/aes67/status');

    if ($result !== false) {
        $data = json_decode($result, true);
        if ($data !== null) {
            return json($data);
        }
    }

    // Fallback: fppd not running or endpoint not available.
    // Shape must match AES67Manager::render_GET() so the page does not have to
    // handle two different layouts -- it previously returned a flat ptpSynced
    // while fppd returns a nested ptp{} object.
    return json(array(
        "pipelines" => array(),
        "ptp" => array(
            "synced" => false,
            // null, not 0: an offset we could not ask for is unknown, and a
            // zero here reads as a perfectly locked clock.  Matches what
            // render_GET() sends when pmc gave no usable master_offset.
            "offsetNs" => null,
            "grandmasterId" => "",
            "grandmasterAddress" => "",
            "grandmasterViaBoundary" => false,
            "portState" => "fppd not responding",
            "isGrandmaster" => false,
            "enabled" => false,
            "domain" => 0,
            "role" => "auto"
        ),
        "discoveredStreams" => array(),
        "active" => false
    ));
}

// Ask fppd for the SDP of every send instance.  Generated there rather than
// here on purpose: the same BuildSDP() that feeds the SAP announcer also feeds
// this, so an exported file cannot drift from what is actually being
// announced, and it carries the live PTP grandmaster in ts-refclk -- neither
// of which this layer can know.  Returns null when fppd is not reachable.
function AES67FetchSDP()
{
    $result = @file_get_contents('http://localhost:32322/aes67/sdp');
    if ($result === false) {
        return null;
    }
    $data = json_decode($result, true);
    if ($data === null || !isset($data['streams'])) {
        return null;
    }
    return $data['streams'];
}

/**
 * Get the SDP session descriptions for the configured AES67 send streams
 *
 * Returns one entry per send instance, each carrying the RFC 4566 session
 * description fppd is announcing for it.  Intended for handing a stream to a
 * tool that cannot see FPP's SAP announcements -- Stream Monitor
 * (https://aes67.app), VLC, or an analyser on another VLAN.
 *
 * @route GET /api/pipewire/aes67/sdp
 * @response 200 Session descriptions for every send instance
 * ```json
 * {"status":"OK","streams":[{"instanceId":1,"name":"AES67 Stream 1","sessionName":"AES67 Stream 1","enabled":true,"sapEnabled":true,"multicastIP":"239.69.0.1","port":5004,"channels":2,"ptime":4,"filename":"aes67_stream_1.sdp","sdp":"v=0\r\n..."}]}
 * ```
 * @response 503 fppd is not running, so there is no applied configuration to describe
 */
function GetAES67SDP()
{
    $streams = AES67FetchSDP();
    if ($streams === null) {
        // Not an error the caller can fix by retrying: without fppd there is
        // no applied config and no PTP grandmaster, so any SDP built here
        // would describe a stream that is not on the wire.
        http_response_code(503);
        return json(array(
            "status" => "ERROR",
            "message" => "fppd is not responding — start fppd and apply the AES67 configuration first.",
            "streams" => array()
        ));
    }
    return json(array("status" => "OK", "streams" => $streams));
}

/**
 * Download one AES67 send stream as a .sdp file
 *
 * The same description as the endpoint above, served as application/sdp with
 * a Content-Disposition filename so it can be saved and opened directly in
 * VLC.  The web UI builds its download from the JSON; this exists so a stream
 * can be pulled with curl from the machine running the monitor.
 *
 * @route GET /api/pipewire/aes67/sdp/{InstanceId}
 * @response 200 The .sdp file for that instance
 * @response 404 No send instance with that id
 * @response 503 fppd is not running
 */
function GetAES67SDPFile()
{
    $id = intval(params('InstanceId'));
    $streams = AES67FetchSDP();
    if ($streams === null) {
        http_response_code(503);
        return json(array("status" => "ERROR", "message" => "fppd is not responding"));
    }
    foreach ($streams as $s) {
        if (isset($s['instanceId']) && intval($s['instanceId']) === $id) {
            $name = isset($s['filename']) ? basename($s['filename']) : ('aes67_' . $id . '.sdp');
            header("Content-Type: application/sdp");
            header("Content-Disposition: attachment; filename=\"" . SanitizeDownloadFilename($name) . "\"");
            // application/sdp has no ExpiresByType rule, so Apache's
            // ExpiresDefault ("access plus 1 year") would apply here and a
            // browser would keep serving this description long after the
            // multicast address or channel count changed.  Setting Expires
            // ourselves also stops mod_expires from overwriting it.
            header("Cache-Control: no-store, must-revalidate");
            header("Expires: 0");
            ob_clean();
            flush();
            echo $s['sdp'];
            return;
        }
    }
    http_response_code(404);
    return json(array("status" => "ERROR", "message" => "No send instance with id " . $id));
}

// GET /api/pipewire/aes67/interfaces
//
// Wired interfaces only.  AES67 needs both PTP (which wants deterministic
// latency and, ideally, hardware timestamping) and steady multicast; Wi-Fi
// gives neither, so a wireless interface offered here would only ever be a
// configuration that fails to sync.  The loopback and the AP-mode/tether
// interfaces FPP itself brings up are dropped for the same reason.
function GetAES67NetworkInterfaces()
{
    $interfaces = array();
    foreach (ListNetworkLinkNames() as $iface) {
        if (preg_match('/^(SoftAp|tether|can)/', $iface))
            continue;
        // sysfs is the reliable wireless test: cfg80211 drivers expose
        // phy80211, older wext drivers expose wireless/
        if (is_dir("/sys/class/net/" . $iface . "/wireless") ||
            file_exists("/sys/class/net/" . $iface . "/phy80211"))
            continue;
        $interfaces[] = $iface;
    }
    return json($interfaces);
}


// AES67 audio-over-IP is managed by AES67Manager in fppd (GStreamer-based).
// Config JSON: $mediaDirectory/config/pipewire-aes67-instances.json
// Apply: POST /api/command {"command":"AES67 Apply"} → fppd rebuilds GStreamer pipelines
// Status: GET /api/pipewire/aes67/status → queries AES67Manager in fppd
// PTP: GstPtpClock (replaces external ptp4l daemon)
// SAP: Built-in C++ SAP announcer (replaces fpp_aes67_sap Python daemon)

/////////////////////////////////////////////////////////////////////////////
//  OPUS RTP MULTI-INSTANCE API
/////////////////////////////////////////////////////////////////////////////

// ─── RTSP video output ────────────────────────────────────────────────────
//
// Config JSON: $mediaDirectory/config/pipewire-rtsp-outputs.json
// Read by RTSPOutputManager (src/mediaoutput/RTSPOutputManager.cpp), which
// serves each mount as a muxed RTSP stream.

function RTSPOutputsConfigFile()
{
    global $settings;
    return $settings['mediaDirectory'] . "/config/pipewire-rtsp-outputs.json";
}

// GET /api/pipewire/rtspoutputs
//
// Server settings only. The streams themselves are Video Output Group members
// -- a group owns its video source, so an RTSP stream inherits it rather than
// naming it a second time where the two could drift apart.
function GetRTSPOutputs()
{
    $configFile = RTSPOutputsConfigFile();
    if (file_exists($configFile)) {
        $data = json_decode(file_get_contents($configFile), true);
        if ($data !== null) {
            unset($data['mounts']);   // pre-restructure configs carried these
            return json($data);
        }
    }
    return json(array("enabled" => false, "port" => 8554));
}

// POST /api/pipewire/rtspoutputs
function SaveRTSPOutputs()
{
    $configFile = RTSPOutputsConfigFile();

    $parsed = json_decode(file_get_contents('php://input'), true);
    if ($parsed === null) {
        http_response_code(400);
        return json(array("status" => "ERROR", "message" => "Invalid JSON"));
    }

    $out = array(
        'enabled' => isset($parsed['enabled']) ? (bool) $parsed['enabled'] : false,
        'port' => isset($parsed['port']) ? intval($parsed['port']) : 8554,
    );
    if ($out['port'] < 1024 || $out['port'] > 65535) {
        $out['port'] = 8554;
    }
    $out['latencyMs'] = isset($parsed['latencyMs']) ? intval($parsed['latencyMs']) : 40;
    if ($out['latencyMs'] < 0 || $out['latencyMs'] > 5000) {
        $out['latencyMs'] = 40;
    }

    file_put_contents($configFile, json_encode($out, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES));
    return json(array("status" => "OK"));
}

// POST /api/pipewire/rtspoutputs/apply
//
// The config file is the interface: fppd re-reads it on this command, the way
// the video input and output pages apply their own changes.
function ApplyRTSPOutputs()
{
    @SendCommand("reloadRTSPOutputs");
    return json(array("status" => "OK"));
}

// GET /api/pipewire/rtspoutputs/status
//
// Live state from fppd: whether the server actually bound its port, and what
// each mount is serving. Distinct from the config above, which is only what
// was last saved.
function GetRTSPOutputsStatus()
{
    $result = @file_get_contents('http://localhost:32322/rtspoutput/status');
    if ($result !== false) {
        $data = json_decode($result, true);
        if ($data !== null) {
            return json($data);
        }
    }

    // Separate "fppd is not answering at all" from "fppd answered, but has no
    // RTSP endpoint". The second means a build without gst-rtsp-server, or an
    // fppd predating this feature, and telling the user it is unreachable
    // sends them to look at the wrong thing entirely. file_get_contents()
    // populates $http_response_header even when it returns false on a 404, and
    // leaves it unset when the connection itself failed.
    $reason = "unreachable";
    if (isset($http_response_header) && count($http_response_header) > 0) {
        $reason = "unsupported";
    }
    return json(array(
        "active" => false,
        "mounts" => array(),
        "unavailable" => true,
        "reason" => $reason,
    ));
}

// GET /api/pipewire/opusrtp/instances
function GetOpusRTPInstances()
{
    global $settings;
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-opus-rtp-instances.json";
    if (file_exists($configFile)) {
        $data = json_decode(file_get_contents($configFile), true);
        if ($data !== null) {
            return json($data);
        }
    }
    return json(array("instances" => array()));
}

// POST /api/pipewire/opusrtp/instances
function SaveOpusRTPInstances()
{
    global $settings;
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-opus-rtp-instances.json";

    $data = file_get_contents('php://input');
    $parsed = json_decode($data, true);
    if ($parsed === null) {
        http_response_code(400);
        return json(array("status" => "ERROR", "message" => "Invalid JSON"));
    }
    if (!isset($parsed['instances']) || !is_array($parsed['instances'])) {
        http_response_code(400);
        return json(array("status" => "ERROR", "message" => "Missing instances array"));
    }
    // Store names the way the generators will write them (PwConfSanitize()),
    // so the node names fppd derives from the saved names match the generated
    // config.
    $parsed = PwConfSanitize($parsed);
    $nextId = 1;
    foreach ($parsed['instances'] as &$inst) {
        if (!isset($inst['id'])) {
            $inst['id'] = $nextId;
        }
        if ($inst['id'] >= $nextId)
            $nextId = $inst['id'] + 1;
        if (empty($inst['name']))
            $inst['name'] = 'Opus RTP Instance ' . $inst['id'];
        if (empty($inst['mode']))
            $inst['mode'] = 'send';
        if (empty($inst['destIP']))
            $inst['destIP'] = '239.69.1.' . $inst['id'];
        if (empty($inst['port']))
            $inst['port'] = 5005;
        if (empty($inst['channels']))
            $inst['channels'] = 2;
        if (!isset($inst['bitrate']))
            $inst['bitrate'] = 128000;
        if (!isset($inst['latency']))
            $inst['latency'] = 50;
        if (!isset($inst['fec']))
            $inst['fec'] = true;
        if (!isset($inst['dtx']))
            $inst['dtx'] = false;
        if (!isset($inst['packetLoss']))
            $inst['packetLoss'] = 5;
        if (!isset($inst['enabled']))
            $inst['enabled'] = true;
    }
    unset($inst);

    file_put_contents($configFile, json_encode($parsed, JSON_PRETTY_PRINT));
    return json(array("status" => "OK"));
}

// POST /api/pipewire/opusrtp/apply
function ApplyOpusRTPInstances()
{
    global $settings;
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-opus-rtp-instances.json";

    if (!file_exists($configFile)) {
        SignalFPPDCommand('Opus RTP Cleanup');
        return json(array("status" => "OK", "message" => "No Opus RTP instances configured"));
    }

    // Same coupling as AES67: an Opus RTP instance being enabled, disabled or
    // renamed changes the opusrtp_*_send node a group member targets, and the
    // send pipeline cannot start until a filter chain feeds it.  fppd holds a
    // sender nothing feeds rather than blocking on it -- see the note above
    // RebuildAudioGraphForSenderChange() -- so this is what starts the stream
    // once it has a group.
    if (RebuildAudioGraphForSenderChange()) {
        return json(array(
            "status" => "OK",
            "message" => "Opus RTP configuration applied; audio graph rebuilt and FPPD restarted"
        ));
    }

    list($ok, $msg) = SignalFPPDCommand('Opus RTP Apply');
    if (!$ok) {
        return json(array("status" => "ERROR", "message" => $msg));
    }

    return json(array(
        "status" => "OK",
        "message" => "Opus RTP configuration applied via GStreamer"
    ));
}

// GET /api/pipewire/opusrtp/status
function GetOpusRTPStatus()
{
    $result = @file_get_contents('http://localhost:32322/opusrtp/status');

    if ($result !== false) {
        $data = json_decode($result, true);
        if ($data !== null) {
            return json($data);
        }
    }

    return json(array(
        "pipelines" => array(),
        "active" => false
    ));
}

// GET /api/pipewire/opusrtp/interfaces
function GetOpusRTPNetworkInterfaces()
{
    return json(ListNetworkLinkNames());
}

// Opus RTP audio streaming is managed by OpusRTPManager in fppd (GStreamer-based).
// Config JSON: $mediaDirectory/config/pipewire-opus-rtp-instances.json
// Apply: POST /api/command {"command":"Opus RTP Apply"} → fppd rebuilds GStreamer pipelines
// Status: GET /api/pipewire/opusrtp/status → queries OpusRTPManager in fppd

/////////////////////////////////////////////////////////////////////////////
// VBAN (VB-Audio Network) send/receive
//
// Unlike AES67 and Opus RTP -- which fppd drives with GStreamer pipelines --
// VBAN has no GStreamer element, so it is carried by PipeWire's own
// module-vban-recv / module-vban-send.  Those are declared in a conf file that
// PipeWire reads at daemon start, which makes this the same shape as the input
// groups config rather than the AES67/Opus managers: write 94-fpp-vban.conf,
// cache a copy in the media dir so it survives reboot, restart the stack.
//
// 94 comes before 96-fpp-input-groups.conf and 97-fpp-audio-groups.conf on
// purpose: a receive node has to exist in the graph before an input group tries
// to link it, and a send node before an output group targets it.
//
// Node naming, matching the aes67_*/opusrtp_* convention the group pages
// already resolve:  vban_<slug>_recv (Audio/Source), vban_<slug>_send (Audio/Sink).

/////////////////////////////////////////////////////////////////////////////
// Helper: PipeWire-safe node slug for a VBAN instance name.
function VBANSlug($name)
{
    $slug = preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower(trim($name)));
    return $slug === '' ? 'instance' : $slug;
}

/////////////////////////////////////////////////////////////////////////////
// Helper: node.name for an instance, per direction ("recv" or "send").
function VBANNodeName($name, $direction)
{
    return 'vban_' . VBANSlug($name) . '_' . $direction;
}

/////////////////////////////////////////////////////////////////////////////
// GET /api/pipewire/vban/instances
function GetVBANInstances()
{
    global $settings;
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-vban-instances.json";
    if (file_exists($configFile)) {
        $data = json_decode(file_get_contents($configFile), true);
        if ($data !== null) {
            return json($data);
        }
    }
    return json(array("instances" => array()));
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/vban/instances
function SaveVBANInstances()
{
    global $settings;
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-vban-instances.json";

    $raw = file_get_contents('php://input');
    $parsed = json_decode($raw, true);
    if ($parsed === null) {
        http_response_code(400);
        return json(array("status" => "ERROR", "message" => "Invalid JSON"));
    }
    if (!isset($parsed['instances']) || !is_array($parsed['instances'])) {
        http_response_code(400);
        return json(array("status" => "ERROR", "message" => "Missing instances array"));
    }
    // Store names the way the generators will write them (PwConfSanitize()),
    // so node names derived from the saved names match the generated config.
    $parsed = PwConfSanitize($parsed);

    $nextId = 1;
    foreach ($parsed['instances'] as &$inst) {
        if (!isset($inst['id']) || intval($inst['id']) <= 0) {
            $inst['id'] = $nextId;
        }
        if ($inst['id'] >= $nextId) {
            $nextId = $inst['id'] + 1;
        }
        if (empty($inst['name']))
            $inst['name'] = 'VBAN Instance ' . $inst['id'];
        if (empty($inst['mode']))
            $inst['mode'] = 'receive';
        // VBAN's default port for both directions.  Voicemeeter uses it too.
        if (empty($inst['port']))
            $inst['port'] = 6980;
        if (empty($inst['channels']))
            $inst['channels'] = 2;
        if (empty($inst['sampleRate']))
            $inst['sampleRate'] = 48000;
        if (empty($inst['format']))
            $inst['format'] = 'S16LE';
        // Blank streamName on a receiver means "accept whatever arrives".
        if (!isset($inst['streamName']))
            $inst['streamName'] = '';
        if (!isset($inst['sourceIP']))
            $inst['sourceIP'] = '0.0.0.0';
        if (!isset($inst['destIP']))
            $inst['destIP'] = '';
        if (!isset($inst['interface']))
            $inst['interface'] = '';
        // The jitter buffer has two opposing failure modes, so neither extreme
        // is safe:
        //
        //  - Too small and ordinary arrival jitter underruns it.  Voicemeeter
        //    emits VBAN in bursts (~5 packets every ~12ms at 103 samples
        //    each), so measured p99 inter-arrival is ~17ms; below about 40ms
        //    that starts to bite.
        //  - Too large and every *reordered* packet costs more.  This module
        //    has no reorder window: a VBAN frame counter that goes backwards
        //    makes it resync, and a resync discards the whole buffer.  So on a
        //    path that reorders, the silence per incident is the buffer size.
        //    Measured on one such link -- same incident rate either way, since
        //    reordering is a property of the network:
        //      200ms -> 8.9% of the audio lost, in 199ms gaps
        //       60ms -> 2.5% of the audio lost, in 59ms gaps
        //
        // 100 is the module's own default and sits clear of both.  Lower it
        // toward 60 when the path reorders, raise it when arrival is erratic.
        if (!isset($inst['latency']))
            $inst['latency'] = 100;
        if (!isset($inst['ttl']))
            $inst['ttl'] = 1;
        if (!isset($inst['dscp']))
            $inst['dscp'] = 34;
        if (!isset($inst['enabled']))
            $inst['enabled'] = true;
    }
    unset($inst);

    // Two senders pointed at the same destination IP+port would interleave two
    // different streams into one VBAN endpoint, which the receiver cannot
    // demultiplex.  Receivers are free to share a port -- GenerateVBANConfig()
    // folds them into a single socket keyed by stream name -- so only senders
    // are checked here.
    $seenSend = array();
    foreach ($parsed['instances'] as $inst) {
        if (empty($inst['enabled']))
            continue;
        $mode = $inst['mode'];
        if ($mode !== 'send' && $mode !== 'both')
            continue;
        $key = strtolower(trim($inst['destIP'])) . ':' . intval($inst['port']);
        if (isset($seenSend[$key])) {
            http_response_code(400);
            return json(array(
                "status" => "ERROR",
                "message" => "Instances '" . $seenSend[$key] . "' and '" . $inst['name'] .
                    "' both send to " . $key . ". Use a different port or destination for one of them."
            ));
        }
        $seenSend[$key] = $inst['name'];
    }

    // Two receivers sharing a port must be told apart by VBAN stream name; a
    // blank name means "match anything" and would swallow the other's audio.
    $seenRecvPort = array();
    foreach ($parsed['instances'] as $inst) {
        if (empty($inst['enabled']))
            continue;
        $mode = $inst['mode'];
        if ($mode !== 'receive' && $mode !== 'both')
            continue;
        $port = intval($inst['port']);
        $sname = trim($inst['streamName']);
        if (!isset($seenRecvPort[$port])) {
            $seenRecvPort[$port] = array();
        }
        foreach ($seenRecvPort[$port] as $prevName => $prevStream) {
            if ($prevStream === '' || $sname === '' || strcasecmp($prevStream, $sname) === 0) {
                http_response_code(400);
                return json(array(
                    "status" => "ERROR",
                    "message" => "Receive instances '" . $prevName . "' and '" . $inst['name'] .
                        "' both listen on port " . $port . " and their stream names do not distinguish them. " .
                        "Give each a different VBAN stream name, or move one to another port."
                ));
            }
        }
        $seenRecvPort[$port][$inst['name']] = $sname;
    }

    file_put_contents($configFile, json_encode($parsed, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES));

    // Trigger a JSON Configuration Backup
    GenerateBackupViaAPI('PipeWire VBAN instances were modified.');

    return json(array("status" => "OK", "data" => $parsed));
}

/////////////////////////////////////////////////////////////////////////////
// Build the contents of 94-fpp-vban.conf from the instance list.
//
// Receivers are grouped by the socket they need (bind address, port and
// interface) because one module-vban-recv owns that socket.  VBAN multiplexes
// several streams onto one port and tells them apart by the 16-byte stream
// name in each packet header, so a shared port is normal rather than a
// conflict -- the grouped module gets one stream.rules entry per instance and
// PipeWire creates a separate node for each as its name appears on the wire.
function GenerateVBANConfig($instances)
{
    $instances = PwConfSanitize($instances);
    $conf = "# Auto-generated by FPP - VBAN (VB-Audio Network) streams\n";
    $conf .= "# Do not edit manually - managed via FPP UI\n";
    $conf .= "# Loaded before 96-fpp-input-groups.conf and 97-fpp-audio-groups.conf\n";
    $conf .= "# so VBAN nodes exist before the groups that link them are created.\n";
    $conf .= "\n";
    $conf .= "context.modules = [\n";

    $emitted = 0;

    // --- Receivers, grouped by socket ---
    $recvGroups = array();
    foreach ($instances as $inst) {
        if (empty($inst['enabled']))
            continue;
        $mode = isset($inst['mode']) ? $inst['mode'] : 'receive';
        if ($mode !== 'receive' && $mode !== 'both')
            continue;

        $sourceIP = trim(isset($inst['sourceIP']) ? $inst['sourceIP'] : '');
        if ($sourceIP === '')
            $sourceIP = '0.0.0.0';
        // Written unquoted as source.ip.
        if (filter_var($sourceIP, FILTER_VALIDATE_IP) === false)
            continue;
        $port = intval(isset($inst['port']) ? $inst['port'] : 6980);
        $iface = PwConfToken(isset($inst['interface']) ? $inst['interface'] : '', '');
        $key = $sourceIP . '|' . $port . '|' . $iface;

        if (!isset($recvGroups[$key])) {
            $recvGroups[$key] = array(
                'sourceIP' => $sourceIP,
                'port' => $port,
                'interface' => $iface,
                // The socket's jitter buffer is shared, so the most tolerant
                // instance on it wins -- a lower one cannot be honoured
                // separately and would only starve its neighbour.
                'latency' => 0,
                'members' => array()
            );
        }
        $lat = intval(isset($inst['latency']) ? $inst['latency'] : 200);
        if ($lat > $recvGroups[$key]['latency'])
            $recvGroups[$key]['latency'] = $lat;
        $recvGroups[$key]['members'][] = $inst;
    }

    foreach ($recvGroups as $grp) {
        $conf .= "  # VBAN Receive: " . implode(', ', array_map(function ($m) {
            return $m['name'];
        }, $grp['members'])) . "\n";
        $conf .= "  { name = libpipewire-module-vban-recv\n";
        $conf .= "    args = {\n";
        $conf .= "      source.ip = " . $grp['sourceIP'] . "\n";
        $conf .= "      source.port = " . $grp['port'] . "\n";
        $conf .= "      sess.latency.msec = " . ($grp['latency'] > 0 ? $grp['latency'] : 200) . "\n";
        if ($grp['interface'] !== '') {
            $conf .= "      local.ifname = \"" . $grp['interface'] . "\"\n";
        }
        $conf .= "      stream.rules = [\n";

        // A blank stream name matches anything, so it has to be emitted after
        // every named rule or it would claim their packets first.
        $ordered = array();
        $catchAll = array();
        foreach ($grp['members'] as $m) {
            if (trim(isset($m['streamName']) ? $m['streamName'] : '') === '') {
                $catchAll[] = $m;
            } else {
                $ordered[] = $m;
            }
        }
        foreach (array_merge($ordered, $catchAll) as $m) {
            $sname = trim(isset($m['streamName']) ? $m['streamName'] : '');
            $nodeName = VBANNodeName($m['name'], 'recv');
            $chans = intval(isset($m['channels']) ? $m['channels'] : 2);
            $positions = PipeWireChannelPositions($chans);
            // "~.*" is a regex match in PipeWire's rule syntax; a bare name is
            // an exact match on the stream name carried in the VBAN header.
            $match = ($sname === '') ? '"~.*"' : '"' . $sname . '"';
            $conf .= "        { matches = [ { sess.name = " . $match . " } ]\n";
            $conf .= "          actions = {\n";
            $conf .= "            create-stream = {\n";
            $conf .= "              node.name = \"" . $nodeName . "\"\n";
            $conf .= "              node.description = \"" . str_replace('"', '', $m['name']) . " (VBAN Receive)\"\n";
            $conf .= "              media.class = \"Audio/Source\"\n";
            $conf .= "              audio.position = [ " . implode(' ', $positions) . " ]\n";
            $conf .= "            }\n";
            $conf .= "          }\n";
            $conf .= "        }\n";
            $emitted++;
        }
        $conf .= "      ]\n";
        $conf .= "    }\n";
        $conf .= "  }\n";
    }

    // --- Senders, one module each ---
    foreach ($instances as $inst) {
        if (empty($inst['enabled']))
            continue;
        $mode = isset($inst['mode']) ? $inst['mode'] : 'receive';
        if ($mode !== 'send' && $mode !== 'both')
            continue;

        $destIP = trim(isset($inst['destIP']) ? $inst['destIP'] : '');
        // Written unquoted as destination.ip.
        if ($destIP === '' || filter_var($destIP, FILTER_VALIDATE_IP) === false)
            continue;
        $port = intval(isset($inst['port']) ? $inst['port'] : 6980);
        $chans = intval(isset($inst['channels']) ? $inst['channels'] : 2);
        $rate = intval(isset($inst['sampleRate']) ? $inst['sampleRate'] : 48000);
        $format = isset($inst['format']) ? $inst['format'] : 'S16LE';
        // Written unquoted as audio.format: only the formats the UI offers.
        if (!in_array($format, array('S16LE', 'S24LE', 'S32LE', 'F32LE'), true))
            $format = 'S16LE';
        $iface = PwConfToken(isset($inst['interface']) ? $inst['interface'] : '', '');
        $nodeName = VBANNodeName($inst['name'], 'send');
        $positions = PipeWireChannelPositions($chans);
        // The stream name the far end matches on.  VBAN caps it at 16 bytes.
        $sname = trim(isset($inst['streamName']) ? $inst['streamName'] : '');
        if ($sname === '')
            $sname = substr('FPP' . $inst['id'], 0, 16);

        $conf .= "  # VBAN Send: " . $inst['name'] . "\n";
        $conf .= "  { name = libpipewire-module-vban-send\n";
        $conf .= "    args = {\n";
        $conf .= "      destination.ip = " . $destIP . "\n";
        $conf .= "      destination.port = " . $port . "\n";
        if ($iface !== '') {
            $conf .= "      local.ifname = \"" . $iface . "\"\n";
        }
        $conf .= "      sess.name = \"" . substr(str_replace('"', '', $sname), 0, 16) . "\"\n";
        $conf .= "      audio.format = " . $format . "\n";
        $conf .= "      audio.rate = " . $rate . "\n";
        $conf .= "      audio.channels = " . $chans . "\n";
        $conf .= "      audio.position = [ " . implode(' ', $positions) . " ]\n";
        $conf .= "      net.ttl = " . intval(isset($inst['ttl']) ? $inst['ttl'] : 1) . "\n";
        $conf .= "      net.dscp = " . intval(isset($inst['dscp']) ? $inst['dscp'] : 34) . "\n";
        $conf .= "      stream.props = {\n";
        $conf .= "        node.name = \"" . $nodeName . "\"\n";
        $conf .= "        node.description = \"" . str_replace('"', '', $inst['name']) . " (VBAN Send)\"\n";
        $conf .= "        media.class = \"Audio/Sink\"\n";
        // Same contract as the AES67 and Opus senders: nothing feeds this node
        // until an Audio Output Group member names it as node.target, so it
        // must not grab whatever happens to be playing.
        $conf .= "        node.autoconnect = false\n";
        $conf .= "      }\n";
        $conf .= "    }\n";
        $conf .= "  }\n";
        $emitted++;
    }

    $conf .= "]\n";

    if ($emitted === 0) {
        return '';
    }
    return $conf;
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/vban/apply
// Regenerates 94-fpp-vban.conf and restarts the PipeWire stack.
//
// PipeWire reads context.modules only at daemon start, so unlike the AES67 and
// Opus apply paths -- which signal fppd to rebuild GStreamer pipelines in
// place -- there is no way to add or remove a VBAN stream without the restart.
function ApplyVBANInstances($skipRestart = false)
{
    global $settings, $SUDO;

    $configFile = $settings['mediaDirectory'] . "/config/pipewire-vban-instances.json";
    $confPath = "/etc/pipewire/pipewire.conf.d/94-fpp-vban.conf";
    $cachedConf = $settings['mediaDirectory'] . "/config/pipewire-vban.conf";

    $conf = '';
    if (file_exists($configFile)) {
        $data = json_decode(file_get_contents($configFile), true);
        if ($data !== null && isset($data['instances']) && is_array($data['instances'])) {
            $conf = GenerateVBANConfig($data['instances']);
        }
    }

    // Nothing enabled -- drop the conf entirely rather than leaving an empty
    // context.modules block for PipeWire to parse.
    if ($conf === '') {
        $had = file_exists($confPath) || file_exists($cachedConf);
        if (file_exists($confPath)) {
            exec($SUDO . " rm -f " . escapeshellarg($confPath));
        }
        if (file_exists($cachedConf)) {
            unlink($cachedConf);
        }
        if ($had && !$skipRestart) {
            $playbackState = StopFppdPlaybackSafe();
            RestartPipeWireStack();
            ResumeFppdPlayback($playbackState);
            return json(array("status" => "OK", "message" => "VBAN streams cleared, PipeWire restarted"));
        }
        return json(array("status" => "OK", "message" => "No VBAN streams configured"));
    }

    // Skip the restart when the generated graph is byte-identical to what
    // PipeWire already loaded -- the restart cascade is expensive and a save
    // that changed only a disabled instance should not cost an audio dropout.
    $unchanged = ($conf === @file_get_contents($confPath));

    exec($SUDO . " /bin/mkdir -p /etc/pipewire/pipewire.conf.d");
    $tmpFile = tempnam(sys_get_temp_dir(), 'fpp_pw_vban_');
    file_put_contents($tmpFile, $conf);
    exec($SUDO . " cp " . escapeshellarg($tmpFile) . " " . escapeshellarg($confPath));
    exec($SUDO . " chmod 644 " . escapeshellarg($confPath));
    unlink($tmpFile);

    // Cache a copy so FPPINIT_Audio can restore it on the next boot.
    file_put_contents($cachedConf, $conf);

    if ($unchanged || $skipRestart) {
        return json(array(
            "status" => "OK",
            "message" => $unchanged ? "VBAN configuration unchanged" : "VBAN configuration written"
        ));
    }

    $playbackState = StopFppdPlaybackSafe();
    RestartPipeWireStack();
    ResumeFppdPlayback($playbackState);

    return json(array(
        "status" => "OK",
        "message" => "VBAN configuration applied and PipeWire restarted"
    ));
}

/////////////////////////////////////////////////////////////////////////////
// GET /api/pipewire/vban/status
//
// Reports, per configured instance, whether its node is actually in the graph.
// For a receiver the module only creates the node once a matching stream name
// has arrived, so a configured-but-absent node is the normal way "nothing is
// being sent to us" looks -- the UI says so rather than calling it an error.
function GetVBANStatus()
{
    global $settings;

    $configFile = $settings['mediaDirectory'] . "/config/pipewire-vban-instances.json";
    $result = array("instances" => array(), "active" => false);

    if (!file_exists($configFile)) {
        return json($result);
    }
    $data = json_decode(file_get_contents($configFile), true);
    if ($data === null || !isset($data['instances'])) {
        return json($result);
    }

    $nodes = GetPipeWireNodeMap();

    foreach ($data['instances'] as $inst) {
        $mode = isset($inst['mode']) ? $inst['mode'] : 'receive';
        $entry = array(
            "id" => isset($inst['id']) ? $inst['id'] : 0,
            "name" => isset($inst['name']) ? $inst['name'] : '',
            "mode" => $mode,
            "enabled" => !empty($inst['enabled']),
            "directions" => array()
        );

        $dirs = array();
        if ($mode === 'receive' || $mode === 'both')
            $dirs[] = 'recv';
        if ($mode === 'send' || $mode === 'both')
            $dirs[] = 'send';

        foreach ($dirs as $dir) {
            $nodeName = VBANNodeName($inst['name'], $dir);
            $present = isset($nodes[$nodeName]);
            if ($present) {
                $result['active'] = true;
            }
            $entry['directions'][] = array(
                "direction" => $dir,
                "nodeName" => $nodeName,
                "present" => $present,
                "state" => $present ? $nodes[$nodeName] : '',
                "detail" => $present
                    ? ''
                    : (empty($inst['enabled'])
                        ? 'Instance is disabled'
                        : ($dir === 'recv'
                            ? 'Waiting for a matching VBAN stream to arrive'
                            : 'Sender not started - check the PipeWire conf was applied'))
            );
        }

        $result['instances'][] = $entry;
    }

    return json($result);
}

/////////////////////////////////////////////////////////////////////////////
// Helper: map of node.name => node state for every node in the live graph.
// Cached for the life of the request -- the status endpoint asks about several
// nodes and the graph cannot change underneath a single response.
function GetPipeWireNodeMap()
{
    global $SUDO;
    static $map = null;

    if ($map !== null) {
        return $map;
    }

    $map = array();
    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp";
    $raw = shell_exec($SUDO . " " . $env . " pw-dump 2>/dev/null");
    $objects = $raw ? json_decode($raw, true) : null;
    if (!is_array($objects)) {
        return $map;
    }
    foreach ($objects as $obj) {
        if (!isset($obj['type']) || $obj['type'] !== 'PipeWire:Interface:Node') {
            continue;
        }
        $props = isset($obj['info']['props']) ? $obj['info']['props'] : null;
        if (!$props || !isset($props['node.name'])) {
            continue;
        }
        $map[$props['node.name']] = isset($obj['info']['state']) ? $obj['info']['state'] : 'unknown';
    }
    return $map;
}

/////////////////////////////////////////////////////////////////////////////
// GET /api/pipewire/vban/interfaces
function GetVBANNetworkInterfaces()
{
    return json(ListNetworkLinkNames());
}

/////////////////////////////////////////////////////////////////////////////
// GET /api/pipewire/graph
// Returns the live PipeWire graph as { nodes, ports, links } for the
// pipeline visualizer page.  Only audio-related nodes are included by
// default; pass ?all=1 to include everything.
function GetPipeWireGraph()
{
    global $SUDO;

    $env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp";
    $raw = shell_exec($SUDO . " " . $env . " pw-dump 2>/dev/null");
    if (empty($raw)) {
        return json(array('nodes' => array(), 'ports' => array(), 'links' => array()));
    }

    $objects = json_decode($raw, true);
    if (!is_array($objects)) {
        return json(array('nodes' => array(), 'ports' => array(), 'links' => array()));
    }

    $showAll = isset($_GET['all']) && $_GET['all'] == '1';

    // Media classes to include in the graph
    $audioClasses = array(
        'Audio/Sink',
        'Audio/Source',
        'Audio/Duplex',
        'Stream/Output/Audio',
        'Stream/Input/Audio',
        'Video/Source',
        'Video/Sink',
        'Stream/Output/Video',
        'Stream/Input/Video',
    );

    // First pass — collect nodes, ports, links
    $nodes = array();
    $ports = array();
    $links = array();
    $audioNodeIds = array();   // set of node IDs that are audio-related

    foreach ($objects as $obj) {
        $type = isset($obj['type']) ? $obj['type'] : '';
        $info = isset($obj['info']) ? $obj['info'] : array();
        $props = isset($info['props']) ? $info['props'] : array();

        if ($type === 'PipeWire:Interface:Node') {
            $mc = isset($props['media.class']) ? $props['media.class'] : '';
            $name = isset($props['node.name']) ? $props['node.name'] : '';
            $desc = isset($props['node.description']) ? $props['node.description'] : $name;
            $nick = isset($props['node.nick']) ? $props['node.nick'] : '';
            $state = isset($info['state']) ? $info['state'] : '';
            $factoryName = isset($props['factory.name']) ? $props['factory.name'] : '';

            // Fix unhelpful descriptions: GStreamer pipewiresrc/pipewiresink nodes
            // inherit the process name ("fppd") as their description.
            // Use node.name to build a better label for known FPP stream nodes.
            if ($desc === 'fppd' || $desc === $name) {
                // AES67 send/receive: aes67_<name>_send → "AES67: <name> (send)"
                if (preg_match('/^aes67_(.+)_(send|recv)$/', $name, $m)) {
                    $aesLabel = str_replace('_', ' ', $m[1]);
                    $aesLabel = ucwords($aesLabel);
                    $desc = "AES67: $aesLabel (" . $m[2] . ")";
                }
                // fppd stream: fppd_stream_N → "FPP Media Stream N"
                elseif (preg_match('/^fppd_stream_(\d+)$/', $name, $m)) {
                    $desc = "FPP Media Stream " . $m[1];
                }
                // fppd video stream: fppd_video_stream_N → "FPP Video Stream N"
                elseif (preg_match('/^fppd_video_stream_(\d+)$/', $name, $m)) {
                    $desc = "FPP Video Stream " . $m[1];
                }
                // Video output group consumer: fpp_video_group_*_mN_type
                elseif (preg_match('/^fpp_video_group_\d+_(.+?)_m(\d+)_(.+)$/', $name, $m)) {
                    $groupLabel = str_replace('_', ' ', ucwords($m[1], '_'));
                    $typeLabel = strtoupper($m[3]);
                    $desc = "Video Out: $groupLabel #$m[2] ($typeLabel)";
                }
            }

            // For ALSA sink/source nodes, prefer node.nick over the generic
            // PipeWire-derived node.description (e.g. "Built-in Audio Stereo").
            // The nick comes from the ALSA driver and identifies the actual hardware.
            // Skip FPP-managed nodes (*.fpp_*) which already have good descriptions.
            if (!empty($nick) && strpos($name, 'alsa_') === 0 && strpos($name, '.fpp_') === false) {
                $profileDesc = isset($props['device.profile.description']) ? $props['device.profile.description'] : '';
                if (!empty($profileDesc)) {
                    $desc = $nick . ' (' . $profileDesc . ')';
                } else {
                    $desc = $nick;
                }
            }

            // Skip non-audio nodes unless ?all=1
            if (!$showAll) {
                if (empty($mc) || !in_array($mc, $audioClasses)) {
                    // Also keep Midi-Bridge? No — skip it.
                    continue;
                }
            }

            $audioNodeIds[$obj['id']] = true;

            // Stash the raw ALSA device path for de-duplication (not sent to client)
            $alsaPath = isset($props['api.alsa.path']) ? $props['api.alsa.path'] : '';

            $node = array(
                'id' => $obj['id'],
                'name' => $name,
                'description' => $desc,
                'nick' => $nick,
                'mediaClass' => $mc,
                'state' => $state,
                'factory' => $factoryName,
                '_alsaPath' => $alsaPath,
                'properties' => array(),
            );

            // Pick interesting properties for the detail panel
            $interesting = array(
                'audio.channels',
                'audio.format',
                'audio.rate',
                'api.alsa.card',
                'api.alsa.card.name',
                'api.alsa.pcm.card',
                'api.alsa.headroom',
                'api.alsa.period-size',
                'api.alsa.period-num',
                'node.latency',
                'node.group',
                'node.sync-group',
                'media.name',
                'media.type',
                'stream.is-live',
                'node.always-process',
                'application.name',
                'application.process.binary',
                'object.path',
                'video.format',
                'format.dsp',
                'fpp.video.stream',
                'fpp.video.slot',
                'fpp.video.connector',
            );
            foreach ($interesting as $key) {
                if (isset($props[$key])) {
                    $node['properties'][$key] = $props[$key];
                }
            }

            $nodes[] = $node;
        } elseif ($type === 'PipeWire:Interface:Port') {
            $ports[] = array(
                'id' => $obj['id'],
                'nodeId' => isset($props['node.id']) ? (int) $props['node.id'] : 0,
                'name' => isset($props['port.name']) ? $props['port.name'] : '',
                'direction' => isset($info['direction']) ? $info['direction'] : '',
                'channel' => isset($props['audio.channel']) ? $props['audio.channel'] :
                    (isset($props['port.name']) ? $props['port.name'] : ''),
            );
        } elseif ($type === 'PipeWire:Interface:Link') {
            $links[] = array(
                'id' => $obj['id'],
                'outputNodeId' => isset($info['output-node-id']) ? (int) $info['output-node-id'] : 0,
                'outputPortId' => isset($info['output-port-id']) ? (int) $info['output-port-id'] : 0,
                'inputNodeId' => isset($info['input-node-id']) ? (int) $info['input-node-id'] : 0,
                'inputPortId' => isset($info['input-port-id']) ? (int) $info['input-port-id'] : 0,
                'state' => isset($info['state']) ? $info['state'] : '',
            );
        }
    }

    // Filter ports & links to only include those belonging to audio nodes
    if (!$showAll) {
        $ports = array_values(array_filter($ports, function ($p) use ($audioNodeIds) {
            return isset($audioNodeIds[$p['nodeId']]);
        }));
        $links = array_values(array_filter($links, function ($l) use ($audioNodeIds) {
            return isset($audioNodeIds[$l['outputNodeId']]) || isset($audioNodeIds[$l['inputNodeId']]);
        }));
    }

    // ── Remove WirePlumber auto-created ALSA nodes that duplicate FPP-managed hardware ──
    // FPP creates its own ALSA adapter nodes (alsa_output.fpp_card*, fpp_alsa_*) with
    // explicit configuration.  WirePlumber also auto-creates nodes for every ALSA card
    // it discovers, producing duplicates that clutter the graph.  Remove the WirePlumber
    // nodes when FPP already manages the same ALSA device path.
    if (!$showAll) {
        // Collect ALSA device paths claimed by FPP-managed nodes
        $fppAlsaPaths = array();
        foreach ($nodes as $n) {
            $nm = $n['name'];
            if (
                !empty($n['_alsaPath']) &&
                (strpos($nm, '.fpp_') !== false || strpos($nm, 'fpp_alsa_') === 0)
            ) {
                // Normalise: "hw:ICUSBAUDIO7D" → "ICUSBAUDIO7D"
                $devId = preg_replace('/^hw:/', '', $n['_alsaPath']);
                $fppAlsaPaths[$devId] = true;
            }
        }
        if (!empty($fppAlsaPaths)) {
            $removedNodeIds = array();
            $nodes = array_values(array_filter($nodes, function ($n) use ($fppAlsaPaths, &$removedNodeIds) {
                $nm = $n['name'];
                // Only consider WirePlumber-created ALSA nodes (not FPP-managed)
                if (
                    empty($n['_alsaPath']) ||
                    strpos($nm, '.fpp_') !== false ||
                    strpos($nm, 'fpp_alsa_') === 0
                ) {
                    return true;
                }
                // Extract card identifier: strip prefix (hw:, front:, surroundNN:)
                // then remove trailing device number (,N) to get just the card id.
                // e.g. "hw:1,0" → "1", "hw:S3,0" → "S3", "front:0,0" → "0"
                $devId = preg_replace('/^(hw|front|surround[0-9]*):/', '', $n['_alsaPath']);
                $devId = preg_replace('/,\d+$/', '', $devId);
                // Also try extracting card ID from object.path:
                // "alsa:acp:ICUSBAUDIO7D:4:playback" → "ICUSBAUDIO7D"
                $objPath = isset($n['properties']['object.path']) ? $n['properties']['object.path'] : '';
                $cardIds = array($devId);
                if (preg_match('/^alsa:acp:([^:]+):/', $objPath, $m)) {
                    $cardIds[] = $m[1];
                }
                foreach ($cardIds as $cid) {
                    if (isset($fppAlsaPaths[$cid])) {
                        $removedNodeIds[$n['id']] = true;
                        return false;
                    }
                }
                return true;
            }));
            // Remove ports and links belonging to removed nodes
            if (!empty($removedNodeIds)) {
                $ports = array_values(array_filter($ports, function ($p) use ($removedNodeIds) {
                    return !isset($removedNodeIds[$p['nodeId']]);
                }));
                $links = array_values(array_filter($links, function ($l) use ($removedNodeIds) {
                    return !isset($removedNodeIds[$l['outputNodeId']]) && !isset($removedNodeIds[$l['inputNodeId']]);
                }));
                // Also remove from audioNodeIds
                foreach ($removedNodeIds as $rid => $_) {
                    unset($audioNodeIds[$rid]);
                }
            }
        }
    }

    // Enrich delay/effect nodes with audio group config (delay, EQ, volume)
    global $settings;
    $groupsFile = $settings['mediaDirectory'] . "/config/pipewire-audio-groups.json";
    if (file_exists($groupsFile)) {
        $groupsCfg = json_decode(file_get_contents($groupsFile), true);
        if (is_array($groupsCfg) && isset($groupsCfg['groups'])) {
            // Build lookup: normalised cardId → member config
            $memberLookup = array(); // 'g{groupId}_{cardId}' → member
            $groupLookup = array();  // groupId → group
            foreach ($groupsCfg['groups'] as $group) {
                $gid = $group['id'];
                $groupLookup[$gid] = $group;
                if (isset($group['members'])) {
                    foreach ($group['members'] as $member) {
                        $cid = strtolower(preg_replace('/[^a-zA-Z0-9_]/', '_', $member['cardId']));
                        $key = 'g' . $gid . '_' . $cid;
                        $memberLookup[$key] = $member;
                    }
                }
            }
            // Match delay nodes (fpp_fx_g{N}_{cardId}) to their member config
            foreach ($nodes as &$node) {
                $nm = $node['name'];
                if (preg_match('/^fpp_fx_g(\d+)_(.+?)(_out)?$/', $nm, $m)) {
                    $key = 'g' . $m[1] . '_' . $m[2];
                    if (isset($memberLookup[$key])) {
                        $mem = $memberLookup[$key];
                        if (isset($mem['delayMs'])) {
                            $node['properties']['fpp.delay.ms'] = $mem['delayMs'];
                        }
                        if (isset($mem['eq']['enabled'])) {
                            $node['properties']['fpp.eq.enabled'] = $mem['eq']['enabled'];
                        }
                    }
                }
                // Enrich group nodes with member count
                if (preg_match('/^fpp_group_/', $nm)) {
                    // Find the group by matching the slugified name
                    foreach ($groupsCfg['groups'] as $group) {
                        $slug = 'fpp_group_' . strtolower(preg_replace('/[^a-zA-Z0-9]+/', '_', $group['name']));
                        if ($nm === $slug && isset($group['members'])) {
                            $node['properties']['fpp.group.members'] = count($group['members']);
                            if (isset($group['latencyCompensate'])) {
                                $node['properties']['fpp.group.latencyCompensate'] = $group['latencyCompensate'];
                            }
                        }
                    }
                }
            }
            unset($node);
        }
    }

    // Enrich video output group nodes with config data
    $videoGroupsFile = $settings['mediaDirectory'] . "/config/pipewire-video-groups.json";
    if (file_exists($videoGroupsFile)) {
        $vgCfg = json_decode(file_get_contents($videoGroupsFile), true);
        if (is_array($vgCfg) && isset($vgCfg['videoOutputGroups'])) {
            foreach ($nodes as &$node) {
                $nm = $node['name'];
                // Match video stream producer nodes
                if (preg_match('/^fppd_video_stream_(\d+)$/', $nm, $m)) {
                    $node['properties']['fpp.video.stream'] = true;
                    $node['properties']['fpp.video.slot'] = intval($m[1]);
                }
                // Match video output consumer nodes
                if (preg_match('/^fpp_video_group_(\d+)_/', $nm, $m)) {
                    $gid = intval($m[1]);
                    $node['properties']['fpp.video.consumer'] = true;
                    $node['properties']['fpp.video.groupId'] = $gid;
                    foreach ($vgCfg['videoOutputGroups'] as $vg) {
                        if (isset($vg['id']) && $vg['id'] == $gid) {
                            $node['properties']['fpp.video.groupName'] = isset($vg['name']) ? $vg['name'] : '';
                            break;
                        }
                    }
                }
            }
            unset($node);
        }
    }

    // Enrich input group nodes with config data + inject virtual fppd stream placeholders
    $igFile = $settings['mediaDirectory'] . "/config/pipewire-input-groups.json";
    $igCfg = null;
    if (file_exists($igFile)) {
        $igCfg = json_decode(file_get_contents($igFile), true);
        if (is_array($igCfg) && isset($igCfg['inputGroups'])) {
            foreach ($nodes as &$node) {
                $nm = $node['name'];
                // Match input group combine-stream nodes (fpp_input_*)
                if (preg_match('/^fpp_input_/', $nm)) {
                    foreach ($igCfg['inputGroups'] as $ig) {
                        $slug = 'fpp_input_' . strtolower(preg_replace('/[^a-zA-Z0-9]+/', '_', $ig['name']));
                        if ($nm === $slug) {
                            $node['properties']['fpp.inputGroup'] = true;
                            $node['properties']['fpp.inputGroup.id'] = isset($ig['id']) ? intval($ig['id']) : 0;
                            $node['properties']['fpp.inputGroup.members'] = isset($ig['members']) ? count($ig['members']) : 0;
                            $node['properties']['fpp.inputGroup.outputs'] = isset($ig['outputs']) ? count($ig['outputs']) : 0;
                            break;
                        }
                    }
                }
                // Match loopback sub-nodes: input.fpp_loopback_ig* / output.fpp_loopback_ig*
                // PipeWire loopback creates only these two sub-nodes (no bare parent)
                if (preg_match('/(?:^|^(?:input|output)\.)fpp_loopback_ig(\d+)_/', $nm, $m)) {
                    $node['properties']['fpp.inputGroup.loopback'] = true;
                    $node['properties']['fpp.inputGroup.id'] = intval($m[1]);
                }
                // Match routing hub nodes (post-effects fan-out)
                if (preg_match('/^fpp_route_ig_(\d+)$/', $nm, $m)) {
                    $node['properties']['fpp.routingHub'] = true;
                    $node['properties']['fpp.inputGroup.id'] = intval($m[1]);
                }
                // Match input group EQ filter-chain nodes
                if (preg_match('/^fpp_fx_ig_(\d+)(_out)?$/', $nm, $m)) {
                    $node['properties']['fpp.inputGroup.eq'] = true;
                    $node['properties']['fpp.inputGroup.id'] = intval($m[1]);
                }
                // Match tee (null-sink fan-out) nodes for fppd streams
                if (preg_match('/^fpp_tee_fppd_stream_(\d+)$/', $nm, $m)) {
                    $node['properties']['fpp.tee'] = true;
                    $node['properties']['fpp.tee.slot'] = intval($m[1]);
                }
                // (Routing loopback nodes removed — combine-stream handles output routing)
            }
            unset($node);
        }
    }

    // ── Inject virtual fppd media stream placeholder nodes ──
    // Always show all 5 fppd stream slots so the graph reveals configured
    // routing even when nothing is playing.  Live nodes replace their
    // virtual counterparts; inactive slots appear with state "not-running".
    $FPPD_STREAM_COUNT = 5;
    // Build a set of live fppd_stream_N node names
    $liveFppdStreams = array();
    foreach ($nodes as $node) {
        if (preg_match('/^fppd_stream_(\d+)$/', $node['name'])) {
            $liveFppdStreams[$node['name']] = true;
        }
    }
    // Build lookup: which input groups each fppd stream slot targets
    // A single fppd_stream can be a member of multiple input groups.
    // When fan-out (tee) is active, the stream targets the tee node.
    $fppdStreamTargets = array(); // streamName => [targetSlug, ...]
    if ($igCfg && isset($igCfg['inputGroups'])) {
        $fppdStreamGroupCount = array(); // sourceId => count
        foreach ($igCfg['inputGroups'] as $ig) {
            if (!isset($ig['enabled']) || !$ig['enabled'])
                continue;
            if (!isset($ig['members']))
                continue;
            foreach ($ig['members'] as $mbr) {
                if (isset($mbr['type']) && $mbr['type'] === 'fppd_stream') {
                    $sid = isset($mbr['sourceId']) ? $mbr['sourceId'] : 'fppd_stream_1';
                    if (!isset($fppdStreamGroupCount[$sid]))
                        $fppdStreamGroupCount[$sid] = 0;
                    $fppdStreamGroupCount[$sid]++;
                }
            }
        }
        foreach ($igCfg['inputGroups'] as $ig) {
            if (!isset($ig['enabled']) || !$ig['enabled'])
                continue;
            if (!isset($ig['members']))
                continue;
            $igSlug = 'fpp_input_' . strtolower(preg_replace('/[^a-zA-Z0-9]+/', '_', $ig['name']));
            foreach ($ig['members'] as $mbr) {
                if (isset($mbr['type']) && $mbr['type'] === 'fppd_stream') {
                    $sid = isset($mbr['sourceId']) ? $mbr['sourceId'] : 'fppd_stream_1';
                    // When fan-out (tee), stream targets the tee node
                    $needsTee = isset($fppdStreamGroupCount[$sid]) && $fppdStreamGroupCount[$sid] > 1;
                    if ($needsTee) {
                        $teeSlug = 'fpp_tee_' . strtolower(preg_replace('/[^a-zA-Z0-9]+/', '_', $sid));
                        if (!isset($fppdStreamTargets[$sid])) {
                            $fppdStreamTargets[$sid] = array($teeSlug);
                        }
                    } else {
                        if (!isset($fppdStreamTargets[$sid])) {
                            $fppdStreamTargets[$sid] = array();
                        }
                        if (!in_array($igSlug, $fppdStreamTargets[$sid])) {
                            $fppdStreamTargets[$sid][] = $igSlug;
                        }
                    }
                }
            }
        }
    }
    // Determine the PipeWireSinkName (output group target when no input groups)
    $defaultTarget = '';
    if (empty($fppdStreamTargets)) {
        $defaultTarget = ReadSettingFromFile('PipeWireSinkName');
    }

    // Virtual node IDs start above any real PipeWire ID
    $maxId = 0;
    foreach ($nodes as $n) {
        if ($n['id'] > $maxId)
            $maxId = $n['id'];
    }
    foreach ($ports as $p) {
        if ($p['id'] > $maxId)
            $maxId = $p['id'];
    }
    foreach ($links as $l) {
        if ($l['id'] > $maxId)
            $maxId = $l['id'];
    }
    $virtualId = $maxId + 10000;

    for ($i = 1; $i <= $FPPD_STREAM_COUNT; $i++) {
        $streamName = "fppd_stream_$i";
        if (isset($liveFppdStreams[$streamName])) {
            // Live node exists — enrich it with routing info
            foreach ($nodes as &$node) {
                if ($node['name'] === $streamName) {
                    $node['properties']['fpp.stream.slot'] = $i;
                    if (isset($fppdStreamTargets[$streamName])) {
                        $targets = $fppdStreamTargets[$streamName];
                        $node['properties']['fpp.stream.target'] = implode(', ', $targets);
                        $node['properties']['fpp.stream.targets'] = $targets;
                    }
                    break;
                }
            }
            unset($node);
            continue;
        }

        // Determine targets for virtual links
        $targets = array();
        if (isset($fppdStreamTargets[$streamName])) {
            $targets = $fppdStreamTargets[$streamName];
        } elseif ($i === 1 && !empty($defaultTarget)) {
            $targets = array($defaultTarget);
        }

        // Create virtual node
        $vNodeId = $virtualId++;
        $nodes[] = array(
            'id' => $vNodeId,
            'name' => $streamName,
            'description' => "FPP Media Stream $i",
            'nick' => '',
            'mediaClass' => 'Stream/Output/Audio',
            'state' => 'not-running',
            'factory' => 'virtual',
            'properties' => array(
                'fpp.stream.slot' => $i,
                'fpp.stream.virtual' => true,
                'fpp.stream.target' => implode(', ', $targets),
                'fpp.stream.targets' => $targets,
                'audio.channels' => 2,
            ),
        );
        // Create virtual FL/FR output ports
        $portFL = $virtualId++;
        $portFR = $virtualId++;
        $ports[] = array('id' => $portFL, 'nodeId' => $vNodeId, 'name' => 'output_FL', 'direction' => 'output', 'channel' => 'FL');
        $ports[] = array('id' => $portFR, 'nodeId' => $vNodeId, 'name' => 'output_FR', 'direction' => 'output', 'channel' => 'FR');

        // Create virtual links to ALL target nodes
        foreach ($targets as $target) {
            // Find the target node's input ports
            $targetNodeId = null;
            foreach ($nodes as $tn) {
                if ($tn['name'] === $target) {
                    $targetNodeId = $tn['id'];
                    break;
                }
            }
            if ($targetNodeId !== null) {
                // Find FL/FR input ports on target
                $targetPortFL = null;
                $targetPortFR = null;
                foreach ($ports as $p) {
                    if ($p['nodeId'] === $targetNodeId && $p['direction'] === 'input') {
                        $ch = preg_replace('/^(playback|capture|input|output)_/', '', $p['name']);
                        if ($ch === 'FL' && !$targetPortFL)
                            $targetPortFL = $p['id'];
                        if ($ch === 'FR' && !$targetPortFR)
                            $targetPortFR = $p['id'];
                    }
                }
                if ($targetPortFL) {
                    $links[] = array(
                        'id' => $virtualId++,
                        'outputNodeId' => $vNodeId,
                        'outputPortId' => $portFL,
                        'inputNodeId' => $targetNodeId,
                        'inputPortId' => $targetPortFL,
                        'state' => 'not-running',
                    );
                }
                if ($targetPortFR) {
                    $links[] = array(
                        'id' => $virtualId++,
                        'outputNodeId' => $vNodeId,
                        'outputPortId' => $portFR,
                        'inputNodeId' => $targetNodeId,
                        'inputPortId' => $targetPortFR,
                        'state' => 'not-running',
                    );
                }
            }
        }
    }

    // ── Inject synthetic video source and consumer nodes ──────────────
    // Video streams use GStreamer's intervideosink/intervideosrc internally
    // rather than PipeWire, so no video nodes appear in the PipeWire graph.
    // Inject virtual source and consumer nodes from the video config files
    // so the graph visualizer shows the complete video routing path.
    $videoSourcesFile = $settings['mediaDirectory'] . "/config/pipewire-video-input-sources.json";
    $videoConsumersFile = $settings['mediaDirectory'] . "/config/pipewire-video-consumers.json";
    if (file_exists($videoSourcesFile)) {
        $vsCfg = json_decode(file_get_contents($videoSourcesFile), true);
        $vcCfg = array();
        if (file_exists($videoConsumersFile)) {
            $vcCfg = json_decode(file_get_contents($videoConsumersFile), true);
            if (!is_array($vcCfg))
                $vcCfg = array();
        }

        // Build lookup of existing PipeWire node names → state for activity detection
        $liveNodeStates = array();
        foreach ($nodes as $n) {
            $liveNodeStates[$n['name']] = $n['state'];
        }

        if (is_array($vsCfg) && isset($vsCfg['videoInputSources'])) {
            foreach ($vsCfg['videoInputSources'] as $vs) {
                if (!isset($vs['enabled']) || !$vs['enabled'])
                    continue;

                $srcNodeName = isset($vs['pipeWireNodeName']) ? $vs['pipeWireNodeName'] : '';
                if (empty($srcNodeName))
                    continue;

                // Skip if this video source already exists as a PipeWire node
                if (isset($liveNodeStates[$srcNodeName]))
                    continue;

                // Detect running state from the paired audio PipeWire node
                $audioNodeName = isset($vs['audioPipeWireNodeName']) ? $vs['audioPipeWireNodeName'] : '';
                $isRunning = !empty($audioNodeName) && isset($liveNodeStates[$audioNodeName])
                    && in_array($liveNodeStates[$audioNodeName], array('running', 'idle'));

                // Build description
                $srcName = isset($vs['name']) ? $vs['name'] : 'Video Source';
                $srcType = isset($vs['type']) ? $vs['type'] : '';
                $w = isset($vs['width']) ? intval($vs['width']) : 0;
                $h = isset($vs['height']) ? intval($vs['height']) : 0;
                $fps = isset($vs['framerate']) ? intval($vs['framerate']) : 0;
                $typeLabel = '';
                if ($srcType === 'urisrc')
                    $typeLabel = 'YouTube';
                elseif ($srcType === 'videotestsrc')
                    $typeLabel = 'Test Pattern';
                elseif ($srcType === 'v4l2src')
                    $typeLabel = 'USB Camera';
                $desc = $srcName;
                if (!empty($typeLabel))
                    $desc .= ' (' . $typeLabel . ')';

                // Create synthetic video source node
                $srcNodeId = $virtualId++;
                $srcPortId = $virtualId++;
                $nodes[] = array(
                    'id' => $srcNodeId,
                    'name' => $srcNodeName,
                    'description' => $desc,
                    'nick' => '',
                    'mediaClass' => 'Video/Source',
                    'state' => $isRunning ? 'running' : 'not-running',
                    'factory' => 'virtual',
                    'properties' => array(
                        'fpp.video.stream' => true,
                        'fpp.video.slot' => isset($vs['id']) ? intval($vs['id']) : 0,
                        'fpp.video.virtual' => true,
                        'video.format' => ($w > 0 ? $w . 'x' . $h . '@' . $fps . 'fps' : ''),
                    ),
                );
                $ports[] = array(
                    'id' => $srcPortId,
                    'nodeId' => $srcNodeId,
                    'name' => 'output_video',
                    'direction' => 'output',
                    'channel' => 'video',
                );
                $audioNodeIds[$srcNodeId] = true;

                // Find consumers that target this source and inject HDMI sink nodes
                foreach ($vcCfg as $vc) {
                    $consumerSrc = isset($vc['sourceNode']) ? $vc['sourceNode'] : '';
                    if ($consumerSrc !== $srcNodeName)
                        continue;

                    $consumerNodeName = isset($vc['pipeWireNodeName']) ? $vc['pipeWireNodeName'] : '';
                    if (empty($consumerNodeName))
                        continue;
                    if (isset($liveNodeStates[$consumerNodeName]))
                        continue;

                    $connector = isset($vc['connector']) ? $vc['connector'] : '';
                    $cw = isset($vc['width']) ? intval($vc['width']) : 0;
                    $ch2 = isset($vc['height']) ? intval($vc['height']) : 0;
                    $consumerDesc = !empty($connector) ? $connector : 'Video Output';
                    if ($cw > 0 && $ch2 > 0) {
                        $consumerDesc .= ' (' . $cw . 'x' . $ch2 . ')';
                    }

                    $consumerNodeId = $virtualId++;
                    $consumerPortId = $virtualId++;
                    $nodes[] = array(
                        'id' => $consumerNodeId,
                        'name' => $consumerNodeName,
                        'description' => $consumerDesc,
                        'nick' => '',
                        'mediaClass' => 'Video/Sink',
                        'state' => $isRunning ? 'running' : 'not-running',
                        'factory' => 'virtual',
                        'properties' => array(
                            'fpp.video.consumer' => true,
                            'fpp.hdmi.direct' => (isset($vc['type']) && $vc['type'] === 'hdmi'),
                            'fpp.hdmi.connector' => $connector,
                            'fpp.video.groupId' => isset($vc['groupId']) ? intval($vc['groupId']) : 0,
                            'fpp.video.groupName' => isset($vc['groupName']) ? $vc['groupName'] : '',
                        ),
                    );
                    $ports[] = array(
                        'id' => $consumerPortId,
                        'nodeId' => $consumerNodeId,
                        'name' => 'input_video',
                        'direction' => 'input',
                        'channel' => 'video',
                    );
                    $audioNodeIds[$consumerNodeId] = true;

                    // Link source → consumer
                    $links[] = array(
                        'id' => $virtualId++,
                        'outputNodeId' => $srcNodeId,
                        'outputPortId' => $srcPortId,
                        'inputNodeId' => $consumerNodeId,
                        'inputPortId' => $consumerPortId,
                        'state' => $isRunning ? 'active' : 'not-running',
                    );
                }
            }
        }

        // Also inject consumers without a sourceNode (on-demand / stream-slot based)
        // so they appear in the graph even when idle.
        // Build lookup: fppd_video_stream_N node/port IDs for linking
        $videoStreamNodes = array();  // slot => array('nodeId'=>..., 'portId'=>..., 'state'=>...)
        foreach ($nodes as $n) {
            if (preg_match('/^fppd_video_stream_(\d+)$/', $n['name'], $m)) {
                $slot = intval($m[1]);
                // Find output port for this node
                $outPort = null;
                foreach ($ports as $p) {
                    if ($p['nodeId'] === $n['id'] && $p['direction'] === 'output') {
                        $outPort = $p['id'];
                        break;
                    }
                }
                // Video streams use GStreamer intervideo (not PipeWire links) so the
                // PipeWire node may stay "suspended" even while video is playing.
                // Check the paired audio node fppd_stream_N for a reliable running state.
                $audioState = isset($liveNodeStates['fppd_stream_' . $slot])
                    ? $liveNodeStates['fppd_stream_' . $slot] : '';
                $effectiveState = $n['state'];
                if (in_array($audioState, array('running', 'idle')) && !in_array($effectiveState, array('running', 'idle'))) {
                    $effectiveState = $audioState;
                }
                $videoStreamNodes[$slot] = array(
                    'nodeId' => $n['id'],
                    'portId' => $outPort,
                    'state' => $effectiveState,
                );
            }
        }

        foreach ($vcCfg as $vc) {
            $consumerSrc = isset($vc['sourceNode']) ? $vc['sourceNode'] : '';
            if (!empty($consumerSrc))
                continue; // already handled above

            $consumerNodeName = isset($vc['pipeWireNodeName']) ? $vc['pipeWireNodeName'] : '';
            if (empty($consumerNodeName))
                continue;
            if (isset($liveNodeStates[$consumerNodeName]))
                continue;

            $connector = isset($vc['connector']) ? $vc['connector'] : '';
            $cw = isset($vc['width']) ? intval($vc['width']) : 0;
            $ch2 = isset($vc['height']) ? intval($vc['height']) : 0;
            $consumerDesc = !empty($connector) ? $connector : 'Video Output';
            if ($cw > 0 && $ch2 > 0) {
                $consumerDesc .= ' (' . $cw . 'x' . $ch2 . ')';
            }

            // Determine if any linked stream slot is active
            $slots = isset($vc['streamSlots']) ? $vc['streamSlots'] : array();
            $anySlotActive = false;
            foreach ($slots as $s) {
                if (
                    isset($videoStreamNodes[$s]) &&
                    in_array($videoStreamNodes[$s]['state'], array('running', 'idle'))
                ) {
                    $anySlotActive = true;
                    break;
                }
            }

            $consumerNodeId = $virtualId++;
            $consumerPortId = $virtualId++;
            $nodes[] = array(
                'id' => $consumerNodeId,
                'name' => $consumerNodeName,
                'description' => $consumerDesc,
                'nick' => '',
                'mediaClass' => 'Video/Sink',
                'state' => $anySlotActive ? 'running' : 'not-running',
                'factory' => 'virtual',
                'properties' => array(
                    'fpp.video.consumer' => true,
                    'fpp.hdmi.direct' => (isset($vc['type']) && $vc['type'] === 'hdmi'),
                    'fpp.hdmi.connector' => $connector,
                    'fpp.video.groupId' => isset($vc['groupId']) ? intval($vc['groupId']) : 0,
                    'fpp.video.groupName' => isset($vc['groupName']) ? $vc['groupName'] : '',
                ),
            );
            $ports[] = array(
                'id' => $consumerPortId,
                'nodeId' => $consumerNodeId,
                'name' => 'input_video',
                'direction' => 'input',
                'channel' => 'video',
            );
            $audioNodeIds[$consumerNodeId] = true;

            // Link fppd_video_stream_N → consumer for each stream slot
            // If no streamSlots specified, link all active video streams
            $linkSlots = $slots;
            if (empty($linkSlots)) {
                $linkSlots = array_keys($videoStreamNodes);
            }
            foreach ($linkSlots as $s) {
                if (!isset($videoStreamNodes[$s]))
                    continue;
                $vsn = $videoStreamNodes[$s];
                if ($vsn['portId'] === null)
                    continue;
                $isActive = in_array($vsn['state'], array('running', 'idle'));
                $links[] = array(
                    'id' => $virtualId++,
                    'outputNodeId' => $vsn['nodeId'],
                    'outputPortId' => $vsn['portId'],
                    'inputNodeId' => $consumerNodeId,
                    'inputPortId' => $consumerPortId,
                    'state' => $isActive ? 'active' : 'not-running',
                );
            }
        }
    }

    // Strip internal fields before returning
    $outNodes = array_values($nodes);
    foreach ($outNodes as &$n) {
        unset($n['_alsaPath']);
    }
    unset($n);

    return json(array(
        'nodes' => $outNodes,
        'ports' => $ports,
        'links' => $links,
    ));
}

/////////////////////////////////////////////////////////////////////////////
// ═══════════════════════════════════════════════════════════════════════════
// VIDEO OUTPUT GROUPS — Route video through PipeWire graph
// ═══════════════════════════════════════════════════════════════════════════
//
// Config file: $mediaDirectory/config/pipewire-video-outputs.json
//
// Each video output defines a consumer that receives fppd's video stream
// via PipeWire: HDMI displays, pixel overlays, or network streams.
//
// Unlike audio groups (which use combine-stream to mix multiple sinks),
// video outputs are 1:1 consumer pipelines.  fppd's GStreamer pipeline tees
// video to a pipewiresink (Stream/Output/Video), and each video output runs
// a pipewiresrc consumer pipeline to drive its destination.
/////////////////////////////////////////////////////////////////////////////

/////////////////////////////////////////////////////////////////////////////
// Helper: Enumerate available DRM/KMS video connectors via sysfs.
// Returns array of { connector, card, connectorId, connected, width, height }
function GetVideoConnectors()
{
    $connectors = array();
    $drmDir = '/sys/class/drm';
    if (!is_dir($drmDir))
        return $connectors;

    $entries = scandir($drmDir);
    foreach ($entries as $entry) {
        // Match cardN-ConnectorName (e.g., card1-HDMI-A-1)
        if (!preg_match('/^card(\d+)-(.+)$/', $entry, $m))
            continue;
        $cardNum = $m[1];
        $connName = $m[2];

        // Skip non-display connectors
        if (strpos($connName, 'Writeback') !== false)
            continue;

        $sysBase = $drmDir . '/' . $entry;
        $statusPath = $sysBase . '/status';
        if (!file_exists($statusPath))
            continue;

        $status = trim(file_get_contents($statusPath));
        $connected = ($status === 'connected');

        $connectorId = 0;
        $cidPath = $sysBase . '/connector_id';
        if (file_exists($cidPath)) {
            $connectorId = intval(trim(file_get_contents($cidPath)));
        }

        $width = 0;
        $height = 0;
        $modesPath = $sysBase . '/modes';
        if (file_exists($modesPath)) {
            $modes = file($modesPath, FILE_IGNORE_NEW_LINES | FILE_SKIP_EMPTY_LINES);
            if (!empty($modes)) {
                $parts = explode('x', $modes[0]);
                if (count($parts) === 2) {
                    $width = intval($parts[0]);
                    $height = intval($parts[1]);
                }
            }
        }

        $connectors[] = array(
            'connector' => $connName,
            'card' => intval($cardNum),
            'cardPath' => '/dev/dri/card' . $cardNum,
            'connectorId' => $connectorId,
            'connected' => $connected,
            'width' => $width,
            'height' => $height,
        );
    }

    // Sort: connected first, then by connector name
    usort($connectors, function ($a, $b) {
        if ($a['connected'] !== $b['connected'])
            return $b['connected'] ? 1 : -1;
        return strcmp($a['connector'], $b['connector']);
    });

    return $connectors;
}

/////////////////////////////////////////////////////////////////////////////
// Helper: Enumerate available PixelOverlay models for video output.
function GetVideoOverlayModels()
{
    $models = array();
    $ctx = stream_context_create(array('http' => array('timeout' => 2)));
    $json = @file_get_contents(LocalWebURL('/api/overlays/models'), false, $ctx);
    if ($json === false)
        return $models;

    $data = json_decode($json, true);
    if (!is_array($data))
        return $models;

    foreach ($data as $model) {
        if (!is_array($model))
            continue;
        $name = isset($model['Name']) ? $model['Name'] : '';
        if (empty($name))
            continue;
        $models[] = array(
            'name' => $name,
            // width/height is the model's real size; Width/Height, when
            // there at all, is only what its config set.
            'width' => intval($model['width'] ?? 0),
            'height' => intval($model['height'] ?? 0),
        );
    }

    return $models;
}

/////////////////////////////////////////////////////////////////////////////
// GET /api/pipewire/video/connectors
// Returns available video connectors (HDMI ports) and overlay models.
function GetVideoOutputTargets()
{
    return json(array(
        'connectors' => GetVideoConnectors(),
        'overlayModels' => GetVideoOverlayModels(),
    ));
}

/////////////////////////////////////////////////////////////////////////////
// GET /api/pipewire/video/groups
function GetPipeWireVideoGroups()
{
    global $settings;
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-video-groups.json";

    if (file_exists($configFile)) {
        $data = json_decode(file_get_contents($configFile), true);
        if ($data === null) {
            $data = array("videoOutputGroups" => array());
        }
    } else {
        $data = array("videoOutputGroups" => array());
    }

    return json($data);
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/video/groups
function SavePipeWireVideoGroups()
{
    global $settings;
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-video-groups.json";

    $data = file_get_contents('php://input');
    $decoded = json_decode($data, true);

    if ($decoded === null) {
        http_response_code(400);
        return json(array("status" => "ERROR", "message" => "Invalid JSON"));
    }

    if (!isset($decoded['videoOutputGroups']) || !is_array($decoded['videoOutputGroups'])) {
        http_response_code(400);
        return json(array("status" => "ERROR", "message" => "Missing 'videoOutputGroups' array"));
    }

    // Assign group IDs if missing
    $maxId = 0;
    foreach ($decoded['videoOutputGroups'] as &$grp) {
        if (isset($grp['id']) && $grp['id'] > $maxId) {
            $maxId = $grp['id'];
        }
    }
    unset($grp);
    foreach ($decoded['videoOutputGroups'] as &$grp) {
        if (!isset($grp['id']) || $grp['id'] <= 0) {
            $maxId++;
            $grp['id'] = $maxId;
        }
    }
    unset($grp);

    $saved = pw_update_json_file($configFile, function (&$cur) use ($decoded) {
        $cur = $decoded;
        return true;
    }, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES);
    if (!$saved)
        return pw_not_saved_response($configFile);

    return json(array("status" => "OK", "message" => "Video output groups saved"));
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/video/groups/apply
//
// Generates consumer config from video output groups and sets
// PipeWireVideoSinkName settings for fppd stream slots.
//
// Video output flow:
//   fppd (pipewiresink Stream/Output/Video) → PipeWire graph → consumers
//
// Each enabled group creates one PipeWire video bus name.  Every member of
// that group becomes a consumer pipeline (pipewiresrc → sink).  All members
// of a group receive the same video signal from the producer.
//
// The primary HDMI output is handled directly by GStreamerOut's kmssink
// (not through PipeWire), so the PipeWire video stream is available for
// ADDITIONAL outputs: a second HDMI port, a PixelOverlay, a network stream.
/////////////////////////////////////////////////////////////////////////////
// Translate a member's region selection into the fractional crop rectangle
// fppd consumes.  Regions are stored as fractions of the source rather than
// pixels so the same configuration splits any resolution -- fppd resolves them
// against the negotiated caps at playback time.
//
// Returns null for a full-frame (or unset) region so the key stays out of the
// consumer config entirely, which is what the C++ default already means.
function VideoRegionToCrop($member)
{
    $region = isset($member['region']) ? $member['region'] : 'full';

    switch ($region) {
        case 'left':
            return array('x' => 0.0, 'y' => 0.0, 'width' => 0.5, 'height' => 1.0);
        case 'right':
            return array('x' => 0.5, 'y' => 0.0, 'width' => 0.5, 'height' => 1.0);
        case 'top':
            return array('x' => 0.0, 'y' => 0.0, 'width' => 1.0, 'height' => 0.5);
        case 'bottom':
            return array('x' => 0.0, 'y' => 0.5, 'width' => 1.0, 'height' => 0.5);
        case 'custom':
            // Stored as percentages in the UI; clamped here so a hand-edited
            // config can't produce a region that crops the frame to nothing.
            $x = isset($member['cropX']) ? floatval($member['cropX']) : 0.0;
            $y = isset($member['cropY']) ? floatval($member['cropY']) : 0.0;
            $w = isset($member['cropWidth']) ? floatval($member['cropWidth']) : 100.0;
            $h = isset($member['cropHeight']) ? floatval($member['cropHeight']) : 100.0;

            $x = max(0.0, min(99.0, $x));
            $y = max(0.0, min(99.0, $y));
            $w = max(1.0, min(100.0 - $x, $w));
            $h = max(1.0, min(100.0 - $y, $h));

            if ($x == 0.0 && $y == 0.0 && $w == 100.0 && $h == 100.0)
                return null;

            return array('x' => $x / 100.0, 'y' => $y / 100.0,
                'width' => $w / 100.0, 'height' => $h / 100.0);
        case 'full':
        default:
            return null;
    }
}

function ApplyPipeWireVideoGroups($overrideData = null)
{
    global $settings, $SUDO;

    $configFile = $settings['mediaDirectory'] . "/config/pipewire-video-groups.json";
    $useOverride = ($overrideData !== null);

    // Helper: clear all video sink settings
    $clearSettings = function () {
        for ($s = 1; $s <= 5; $s++) {
            $key = ($s === 1) ? 'PipeWireVideoSinkName' : "PipeWireVideoSinkName_$s";
            WriteSettingToFile($key, '');
            @SendCommand("SetSetting,$key,");
        }
    };

    if ($useOverride) {
        $data = $overrideData;
        if ($data === null || !isset($data['videoOutputGroups']) || empty($data['videoOutputGroups'])) {
            $clearSettings();
            return json(array("status" => "OK", "message" => "No video output groups configured"));
        }
    } else {
        if (!file_exists($configFile)) {
            $clearSettings();
            return json(array("status" => "OK", "message" => "No video output groups configured"));
        }

        $data = json_decode(file_get_contents($configFile), true);
        if ($data === null || !isset($data['videoOutputGroups']) || empty($data['videoOutputGroups'])) {
            $clearSettings();
            return json(array("status" => "OK", "message" => "Video output groups cleared"));
        }
    }

    // Resolve hardware info once
    $connectors = GetVideoConnectors();
    $connectorMap = array();
    foreach ($connectors as $c) {
        $connectorMap[$c['connector']] = $c;
    }

    // Build consumer config from enabled groups + members
    $consumerConfig = array();
    // Mount paths are server-wide, so uniqueness is checked across every group,
    // not within one.
    $seenRtspMounts = array();
    $enabledGroupCount = 0;
    $generated = array(); // group id => the generated names saved back below

    foreach ($data['videoOutputGroups'] as &$grp) {
        if (!isset($grp['enabled']) || !$grp['enabled'])
            continue;
        if (!isset($grp['members']) || empty($grp['members']))
            continue;

        $enabledGroupCount++;

        // Generate stable group PipeWire node name
        $groupSlug = preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower(isset($grp['name']) ? $grp['name'] : 'group'));
        $grp['pipeWireNodeName'] = "fpp_video_group_" . $grp['id'] . "_" . $groupSlug;
        $generated[intval($grp['id'])] = array('pipeWireNodeName' => $grp['pipeWireNodeName'], 'members' => array());

        $memberIdx = 0;
        foreach ($grp['members'] as $memberKey => $member) {
            $type = isset($member['type']) ? $member['type'] : '';
            if (empty($type))
                continue;

            $memberIdx++;
            $memberSlug = preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($type));
            $nodeName = $grp['pipeWireNodeName'] . "_m" . $memberIdx . "_" . $memberSlug;

            $entry = array(
                'groupId' => $grp['id'],
                'groupName' => isset($grp['name']) ? $grp['name'] : 'Group ' . $grp['id'],
                'groupNodeName' => $grp['pipeWireNodeName'],
                'type' => $type,
                'pipeWireNodeName' => $nodeName,
            );

            // If the group targets a persistent video input source, pass it
            // through so VideoOutputManager starts the consumer immediately.
            if (isset($grp['videoSource']) && !empty($grp['videoSource'])) {
                $entry['sourceNode'] = $grp['videoSource'];
            }

            // Pass stream slot filter so VideoOutputManager only starts
            // this consumer for matching fppd media stream slots.
            if (isset($grp['streamSlots']) && is_array($grp['streamSlots']) && !empty($grp['streamSlots'])) {
                $entry['streamSlots'] = array_values(array_map('intval', $grp['streamSlots']));
            }

            switch ($type) {
                case 'hdmi':
                    $conn = isset($member['connector']) ? $member['connector'] : '';
                    if (empty($conn) || !isset($connectorMap[$conn]))
                        continue 2;
                    $c = $connectorMap[$conn];
                    $entry['connector'] = $conn;
                    $entry['cardPath'] = $c['cardPath'];
                    $entry['connectorId'] = $c['connectorId'];
                    $entry['width'] = $c['width'];
                    $entry['height'] = $c['height'];
                    $entry['scaling'] = isset($member['scaling']) ? $member['scaling'] : 'fit';
                    $crop = VideoRegionToCrop($member);
                    if ($crop !== null)
                        $entry['crop'] = $crop;
                    $entry['name'] = $conn;
                    break;

                case 'overlay':
                    $modelName = isset($member['overlayModel']) ? $member['overlayModel'] : '';
                    if (empty($modelName))
                        continue 2;
                    $entry['overlayModel'] = $modelName;
                    $entry['name'] = 'Overlay: ' . $modelName;
                    break;

                case 'rtp':
                    $entry['address'] = isset($member['address']) ? $member['address'] : '239.0.0.1';
                    $entry['port'] = isset($member['port']) ? intval($member['port']) : 5004;
                    $entry['encoding'] = isset($member['encoding']) ? $member['encoding'] : 'h264';
                    $encLabel = strtoupper($entry['encoding']);
                    $entry['name'] = 'RTP ' . $entry['address'] . ':' . $entry['port'] . ' (' . $encLabel . ')';
                    break;

                case 'rtsp':
                    // Only the path lives on the member: host and port belong
                    // to the server, configured once under RTSP Video Outputs.
                    // Keep it to characters that cannot change the meaning of
                    // the URL. fppd normalises it too -- it must not trust a
                    // config file it did not write -- but doing it here means
                    // the UI shows the path the user will actually get.
                    $mount = preg_replace('/[^a-zA-Z0-9\/_-]/', '', isset($member['mountPoint']) ? $member['mountPoint'] : '');
                    if ($mount === '' || $mount === '/') {
                        $mount = '/group' . $grp['id'] . '_m' . $memberIdx;
                    }
                    if ($mount[0] !== '/') {
                        $mount = '/' . $mount;
                    }
                    // Two mounts on one path would silently shadow each other,
                    // and mount paths are server-wide, not per group.
                    if (in_array($mount, $seenRtspMounts)) {
                        $mount = rtrim($mount, '/') . '_g' . $grp['id'] . 'm' . $memberIdx;
                    }
                    $seenRtspMounts[] = $mount;
                    $entry['mountPoint'] = $mount;

                    $venc = isset($member['videoEncoding']) ? $member['videoEncoding'] : 'h264';
                    if (!in_array($venc, array('h264', 'h265', 'mjpeg'))) {
                        $venc = 'h264';
                    }
                    $entry['videoEncoding'] = $venc;
                    $entry['videoBitrate'] = isset($member['videoBitrate']) ? intval($member['videoBitrate']) : 4000;
                    $entry['width'] = isset($member['width']) ? intval($member['width']) : 1280;
                    $entry['height'] = isset($member['height']) ? intval($member['height']) : 720;
                    $entry['framerate'] = isset($member['framerate']) ? intval($member['framerate']) : 30;
                    $entry['audioEnabled'] = isset($member['audioEnabled']) ? (bool) $member['audioEnabled'] : false;
                    $entry['audioBitrate'] = isset($member['audioBitrate']) ? intval($member['audioBitrate']) : 128000;
                    // An Audio Output Group targets this name, so it has to be
                    // stable and unique across every mount on the server.
                    $entry['audioNodeName'] = 'fpp_rtsp_audio_' . $grp['id'] . '_' . $memberIdx;
                    $entry['name'] = 'RTSP ' . $mount;
                    // Write the generated values back onto the member ($grp is
                    // taken by reference) so the group page can show which node
                    // to route audio to, and the mount path as normalised.
                    $grp['members'][$memberKey]['mountPoint'] = $mount;
                    $grp['members'][$memberKey]['audioNodeName'] = $entry['audioNodeName'];
                    $generated[intval($grp['id'])]['members'][$memberKey] = array('mountPoint' => $mount, 'audioNodeName' => $entry['audioNodeName'],
                        'was' => isset($member['mountPoint']) ? $member['mountPoint'] : null);
                    break;

                default:
                    continue 2;
            }

            $consumerConfig[] = $entry;
        }
    }
    unset($grp);

    // Save back the generated node names: only those, onto the file as it is
    // now, so a save made meanwhile isn't undone
    if (!$useOverride) {
        pw_update_json_file($configFile, function (&$fresh) use ($generated) {
            if (!is_array($fresh) || !isset($fresh['videoOutputGroups']) || !is_array($fresh['videoOutputGroups'])) {
                return false;
            }
            foreach ($fresh['videoOutputGroups'] as &$fg) {
                $gid = isset($fg['id']) ? intval($fg['id']) : 0;
                if (!isset($generated[$gid]))
                    continue;
                $fg['pipeWireNodeName'] = $generated[$gid]['pipeWireNodeName'];
                foreach ($generated[$gid]['members'] as $memberKey => $vals) {
                    // Only onto the same member: a save meanwhile may have moved another into its place
                    $fm = isset($fg['members'][$memberKey]) ? $fg['members'][$memberKey] : null;
                    if (is_array($fm) && (isset($fm['type']) ? $fm['type'] : '') === 'rtsp'
                        && (isset($fm['mountPoint']) ? $fm['mountPoint'] : null) === $vals['was']) {
                        $fg['members'][$memberKey]['mountPoint'] = $vals['mountPoint'];
                        $fg['members'][$memberKey]['audioNodeName'] = $vals['audioNodeName'];
                    }
                }
            }
            unset($fg);
            return true;
        }, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES);
    }

    // Write consumer config (read by fppd VideoOutputManager)
    $consumerFile = $settings['mediaDirectory'] . "/config/pipewire-video-consumers.json";
    file_put_contents($consumerFile, json_encode($consumerConfig, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES));

    // Set PipeWireVideoSinkName for stream slots.
    // A non-empty value tells fppd to create a pipewiresink for video on
    // that stream slot.  We enable all slots that have at least one group
    // targeting them (or all slots if no group restricts via streamSlots).
    if ($enabledGroupCount > 0) {
        // Determine which stream slots need video enabled
        $slotsNeeded = array();
        $anyGroupUnrestricted = false;
        foreach ($data['videoOutputGroups'] as $grp) {
            if (!isset($grp['enabled']) || !$grp['enabled'])
                continue;
            if (!isset($grp['members']) || empty($grp['members']))
                continue;
            if (isset($grp['streamSlots']) && is_array($grp['streamSlots']) && !empty($grp['streamSlots'])) {
                foreach ($grp['streamSlots'] as $slot) {
                    $slotsNeeded[intval($slot)] = true;
                }
            } else {
                // Group has no slot restriction — enable all slots
                $anyGroupUnrestricted = true;
            }
        }

        $videoSinkName = "fpp_video_bus";
        for ($s = 1; $s <= 5; $s++) {
            $key = ($s === 1) ? 'PipeWireVideoSinkName' : "PipeWireVideoSinkName_$s";
            if ($anyGroupUnrestricted || isset($slotsNeeded[$s])) {
                WriteSettingToFile($key, $videoSinkName);
                SetFppdSetting($key, $videoSinkName);
            } else {
                WriteSettingToFile($key, '');
                @SendCommand("SetSetting,$key,");
            }
        }
    } else {
        $clearSettings();
    }

    // Install / update WirePlumber hook (already has video patterns)
    InstallWirePlumberFppLinkingHook($SUDO);

    // Signal fppd to reload video consumer config
    @SendCommand("reloadVideoOutputs");
    // The RTSP server's streams are group members too, and it reads the same
    // consumer list, so it has to be told as well.
    @SendCommand("reloadRTSPOutputs");

    return json(array(
        "status" => "OK",
        "message" => $enabledGroupCount . " video output group(s) with " . count($consumerConfig) . " consumer(s) configured",
        "consumers" => $consumerConfig,
    ));
}

/////////////////////////////////////////////////////////////////////////////
// GET /api/pipewire/video/input-sources
function GetPipeWireVideoInputSources()
{
    global $settings;
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-video-input-sources.json";

    if (file_exists($configFile)) {
        $data = json_decode(file_get_contents($configFile), true);
        if ($data === null) {
            $data = array("videoInputSources" => array());
        }
    } else {
        $data = array("videoInputSources" => array());
    }

    // Compute pipeWireNodeName and audioPipeWireNodeName for each source
    if (isset($data['videoInputSources'])) {
        foreach ($data['videoInputSources'] as &$src) {
            if (isset($src['id'])) {
                $nameSlug = preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower(isset($src['name']) ? $src['name'] : 'source'));
                $src['pipeWireNodeName'] = "fpp_video_src_" . $src['id'] . "_" . $nameSlug;
                $src['audioPipeWireNodeName'] = "fpp_audio_src_" . $src['id'] . "_" . $nameSlug;
            }
        }
        unset($src);
    }

    return json($data);
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/video/input-sources
function SavePipeWireVideoInputSources()
{
    global $settings;
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-video-input-sources.json";

    $data = file_get_contents('php://input');
    $decoded = json_decode($data, true);

    if ($decoded === null) {
        http_response_code(400);
        return json(array("status" => "ERROR", "message" => "Invalid JSON"));
    }

    if (!isset($decoded['videoInputSources']) || !is_array($decoded['videoInputSources'])) {
        http_response_code(400);
        return json(array("status" => "ERROR", "message" => "Missing 'videoInputSources' array"));
    }

    // Assign source IDs if missing
    $maxId = 0;
    foreach ($decoded['videoInputSources'] as &$src) {
        if (isset($src['id']) && $src['id'] > $maxId) {
            $maxId = $src['id'];
        }
    }
    unset($src);
    foreach ($decoded['videoInputSources'] as &$src) {
        if (!isset($src['id']) || $src['id'] <= 0) {
            $maxId++;
            $src['id'] = $maxId;
        }
    }
    unset($src);

    $jsonOut = json_encode($decoded, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES);
    file_put_contents($configFile, $jsonOut);

    return json(array("status" => "OK", "message" => "Video input sources saved"));
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/video/input-sources/apply
//
// Generates the flat source config array read by fppd VideoInputManager
// and signals fppd to reload.
function ApplyPipeWireVideoInputSources()
{
    global $settings;

    $configFile = $settings['mediaDirectory'] . "/config/pipewire-video-input-sources.json";

    if (!file_exists($configFile)) {
        // Remove generated config and signal fppd
        $genFile = $settings['mediaDirectory'] . "/config/pipewire-video-input-sources-gen.json";
        @unlink($genFile);
        @SendCommand("reloadVideoInputs");
        return json(array("status" => "OK", "message" => "No video input sources configured"));
    }

    $data = json_decode(file_get_contents($configFile), true);
    if ($data === null || !isset($data['videoInputSources']) || empty($data['videoInputSources'])) {
        $genFile = $settings['mediaDirectory'] . "/config/pipewire-video-input-sources-gen.json";
        @unlink($genFile);
        @SendCommand("reloadVideoInputs");
        return json(array("status" => "OK", "message" => "Video input sources cleared"));
    }

    // Build flat source array for fppd
    $sourceConfig = array();
    $enabledCount = 0;

    foreach ($data['videoInputSources'] as &$src) {
        $type = isset($src['type']) ? $src['type'] : '';
        if (empty($type))
            continue;

        // Generate stable PipeWire node name
        $nameSlug = preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower(isset($src['name']) ? $src['name'] : 'source'));
        $src['pipeWireNodeName'] = "fpp_video_src_" . $src['id'] . "_" . $nameSlug;
        $src['audioPipeWireNodeName'] = "fpp_audio_src_" . $src['id'] . "_" . $nameSlug;

        $enabled = isset($src['enabled']) ? (bool) $src['enabled'] : true;
        $audioEnabled = isset($src['audioEnabled']) ? (bool) $src['audioEnabled'] : false;

        $entry = array(
            'id' => $src['id'],
            'name' => isset($src['name']) ? $src['name'] : 'Source ' . $src['id'],
            'type' => $type,
            'pipeWireNodeName' => $src['pipeWireNodeName'],
            'enabled' => $enabled,
            'width' => isset($src['width']) ? intval($src['width']) : 320,
            'height' => isset($src['height']) ? intval($src['height']) : 240,
            'framerate' => isset($src['framerate']) ? intval($src['framerate']) : 10,
            'audioEnabled' => $audioEnabled,
            'audioPipeWireNodeName' => $src['audioPipeWireNodeName'],
        );

        switch ($type) {
            case 'videotestsrc':
                $entry['pattern'] = isset($src['pattern']) ? $src['pattern'] : 'smpte';
                break;
            case 'v4l2src':
                $entry['device'] = isset($src['device']) ? $src['device'] : '/dev/video0';

                // Device controls.  Every one of these defaults to "leave
                // the camera's own setting alone" so a source configured
                // before they existed keeps behaving identically.
                $plf = isset($src['powerLineFrequency']) ? intval($src['powerLineFrequency']) : -1;
                $entry['powerLineFrequency'] = ($plf >= 0 && $plf <= 2) ? $plf : -1;

                $em = isset($src['exposureMode']) ? $src['exposureMode'] : 'camera';
                $entry['exposureMode'] = in_array($em, array('auto', 'manual')) ? $em : 'camera';

                // 100us units, so 1..10000 is 0.1ms..1s.  The camera's own
                // range is applied on top of this by V4L2Device.
                $et = isset($src['exposureTime100us']) ? intval($src['exposureTime100us']) : -1;
                $entry['exposureTime100us'] = ($et >= 1 && $et <= 10000) ? $et : -1;

                $df = isset($src['dynamicFramerate']) ? intval($src['dynamicFramerate']) : -1;
                $entry['dynamicFramerate'] = ($df === 0 || $df === 1) ? $df : -1;
                break;
            case 'rtspsrc':
                $entry['uri'] = isset($src['uri']) ? $src['uri'] : '';
                $entry['latency'] = isset($src['latency']) ? intval($src['latency']) : 200;
                if (empty($entry['uri']))
                    continue 2;
                break;
            case 'urisrc':
                $entry['uri'] = isset($src['uri']) ? $src['uri'] : '';
                $entry['bufferSec'] = isset($src['bufferSec']) ? floatval($src['bufferSec']) : 3.0;
                if (empty($entry['uri']))
                    continue 2;
                break;
            case 'rtpsrc':
                $entry['port'] = isset($src['port']) ? intval($src['port']) : 5004;
                $entry['encoding'] = isset($src['encoding']) ? $src['encoding'] : 'H264';
                $entry['multicastGroup'] = isset($src['multicastGroup']) ? $src['multicastGroup'] : '';
                if ($entry['port'] < 1024 || $entry['port'] > 65535)
                    $entry['port'] = 5004;
                break;
            default:
                continue 2;
        }

        if ($enabled) {
            $enabledCount++;
        }

        $sourceConfig[] = $entry;
    }
    unset($src);

    // Save back with generated node names
    file_put_contents($configFile, json_encode($data, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES));

    // Write generated config (read by fppd VideoInputManager)
    $genFile = $settings['mediaDirectory'] . "/config/pipewire-video-input-sources.json";
    file_put_contents($genFile, json_encode($data, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES));

    // Write flat array read by fppd
    $fppFile = $settings['mediaDirectory'] . "/config/pipewire-video-input-sources-gen.json";
    file_put_contents($fppFile, json_encode($sourceConfig, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES));

    // Signal fppd to reload video input sources
    @SendCommand("reloadVideoInputs");

    return json(array(
        "status" => "OK",
        "message" => $enabledCount . " video input source(s) configured",
        "sources" => $sourceConfig,
    ));
}

/////////////////////////////////////////////////////////////////////////////
// GET /api/pipewire/video/input-sources/v4l2-devices
// Returns available V4L2 video capture devices.
//
// Only single-planar capture devices are returned.  That is deliberate:
// GStreamer's v4l2src (what VideoInputManager builds its pipelines around)
// only handles single-planar V4L2 capture, and every UVC webcam / USB
// capture dongle sets V4L2_CAP_VIDEO_CAPTURE (0x1).  Filtering on a
// substring match of "Video Capture" instead — as this used to — matched
// the Pi's internal m2m nodes (rpi-hevc-dec's "Format Video Capture
// Multiplanar:" heading, and pispbe's CAPTURE_MPLANE nodes), so the
// dropdown was full of decoder/ISP devices that can never produce a
// picture, with no way for the user to tell which entry was their camera.
function GetV4L2Devices()
{
    $devices = array();

    // Enumerate /dev/video* devices
    $videoDevs = glob('/dev/video*');
    if ($videoDevs === false) {
        return json(array("devices" => array()));
    }

    // V4L2 capability bits (linux/videodev2.h)
    $V4L2_CAP_VIDEO_CAPTURE = 0x00000001;
    $V4L2_CAP_VIDEO_OUTPUT = 0x00000002;
    $V4L2_CAP_VIDEO_M2M = 0x00008000;

    foreach ($videoDevs as $devPath) {
        // Use v4l2-ctl to get device capabilities
        $output = array();
        $ret = 0;
        exec("v4l2-ctl -d " . escapeshellarg($devPath) . " --all 2>/dev/null", $output, $ret);
        if ($ret !== 0)
            continue;

        $info = implode("\n", $output);

        // Prefer "Device Caps" (what this node can do) over "Capabilities"
        // (what the whole physical device can do across all its nodes).
        if (!preg_match('/Device Caps\s*:\s*0x([0-9a-fA-F]+)/', $info, $m) &&
            !preg_match('/Capabilities\s*:\s*0x([0-9a-fA-F]+)/', $info, $m)) {
            continue;
        }
        $caps = hexdec($m[1]);

        // Must be a single-planar capture node, and must not be a
        // memory-to-memory (decoder/encoder/ISP) or output node.
        if (!($caps & $V4L2_CAP_VIDEO_CAPTURE))
            continue;
        if ($caps & ($V4L2_CAP_VIDEO_OUTPUT | $V4L2_CAP_VIDEO_M2M))
            continue;

        // Extract device name
        $name = $devPath;
        if (preg_match('/Card type\s*:\s*(.+)/', $info, $m)) {
            $name = trim($m[1]);
        }

        // Bus info distinguishes two identical cameras from each other.
        $bus = '';
        if (preg_match('/Bus info\s*:\s*(.+)/', $info, $m)) {
            $bus = trim($m[1]);
        }

        // The camera's *current* anti-flicker setting, parsed out of the
        // --all output we already have.  Surfacing it matters: a camera
        // whose power_line_frequency is set for the wrong region bands or
        // pulses under mains lighting, and the symptom (flicker) gives no
        // hint that a device control is responsible.  0 = disabled,
        // 1 = 50Hz, 2 = 60Hz, null = camera has no such control.
        $powerLine = null;
        if (preg_match('/power_line_frequency\s+0x[0-9a-fA-F]+\s*\(menu\)\s*:.*?value=(\d+)/', $info, $m)) {
            $powerLine = intval($m[1]);
        }

        $devices[] = array(
            'device' => $devPath,
            'name' => $name,
            'busInfo' => $bus,
            'powerLineFrequency' => $powerLine,
            'hasExposureControls' => (strpos($info, 'auto_exposure') !== false),
            'modes' => GetV4L2DeviceModes($devPath),
        );
    }

    return json(array("devices" => $devices));
}

/////////////////////////////////////////////////////////////////////////////
// Return the discrete capture modes a V4L2 device actually supports, as
// [ {format, width, height, framerates[]}, ... ].
//
// The UI uses this to offer real resolutions instead of free-text boxes:
// a webcam only negotiates its native sizes, so an arbitrary value like
// 240x135 @ 10fps fails to start with nothing but "failed to start" in
// the log.
function GetV4L2DeviceModes($devPath)
{
    $modes = array();
    $output = array();
    $ret = 0;
    exec("v4l2-ctl -d " . escapeshellarg($devPath) . " --list-formats-ext 2>/dev/null", $output, $ret);
    if ($ret !== 0)
        return $modes;

    $curFormat = '';
    $curSize = null;
    foreach ($output as $line) {
        if (preg_match("/\[\d+\]:\s*'(\w+)'/", $line, $m)) {
            $curFormat = $m[1];
            $curSize = null;
        } else if (preg_match('/Size:\s*Discrete\s*(\d+)x(\d+)/', $line, $m)) {
            if ($curSize !== null)
                $modes[] = $curSize;
            $curSize = array(
                'format' => $curFormat,
                'width' => intval($m[1]),
                'height' => intval($m[2]),
                'framerates' => array(),
            );
        } else if ($curSize !== null &&
                   preg_match('/Interval:\s*Discrete\s*[\d.]+s\s*\(([\d.]+)\s*fps\)/', $line, $m)) {
            $fps = intval(round(floatval($m[1])));
            if ($fps > 0 && !in_array($fps, $curSize['framerates']))
                $curSize['framerates'][] = $fps;
        }
    }
    if ($curSize !== null)
        $modes[] = $curSize;

    return $modes;
}

/////////////////////////////////////////////////////////////////////////////
// GET /api/pipewire/video/input-sources/:id/preview
// Returns a JPEG snapshot of a video input source, for the config page's
// live preview.  Two paths, because a capture device can only be opened once:
//   - source running in fppd -> ask fppd, which taps its intervideo channel
//   - source stopped/disabled -> grab straight off the device ourselves, so
//     the operator can confirm they picked the right camera before enabling it
// Ask fppd for a frame from a running source.  Returns the JPEG bytes, or
// false when the source isn't running (or fppd isn't answering).
function FetchFppdVideoPreview($id, $width)
{
    $ctx = stream_context_create(array('http' => array('timeout' => 4)));
    $jpeg = @file_get_contents('http://localhost:32322/videoinput/preview?id=' . intval($id) .
                               '&width=' . intval($width), false, $ctx);
    if ($jpeg !== false && strlen($jpeg) > 2 && substr($jpeg, 0, 2) === "\xFF\xD8")
        return $jpeg;
    return false;
}

function GetVideoInputPreview()
{
    global $settings;

    $id = intval(params('id'));
    $width = isset($_GET['width']) ? intval($_GET['width']) : 320;
    if ($width < 32)
        $width = 32;
    if ($width > 1280)
        $width = 1280;

    // Read the source config up front rather than only on the fallback path.
    // A test pattern the operator has just picked but not saved yet has to be
    // recognised *before* fppd is asked for a frame, because fppd would answer
    // with the pattern it is actually running -- i.e. the previously saved one
    // -- and the preview would sit there unchanged no matter what was selected.
    $sourcesFile = $settings['mediaDirectory'] . "/config/pipewire-video-input-sources.json";
    $device = '';
    $srcType = '';
    $pattern = 'smpte';
    $srcWidth = 320;
    $srcHeight = 240;
    if (file_exists($sourcesFile)) {
        $data = json_decode(file_get_contents($sourcesFile), true);
        if (is_array($data) && isset($data['videoInputSources'])) {
            foreach ($data['videoInputSources'] as $src) {
                if (intval($src['id']) === $id) {
                    $srcType = isset($src['type']) ? $src['type'] : '';
                    $device = isset($src['device']) ? $src['device'] : '';
                    $pattern = isset($src['pattern']) ? $src['pattern'] : 'smpte';
                    $srcHeight = isset($src['height']) ? intval($src['height']) : 240;
                    $srcWidth = isset($src['width']) ? intval($src['width']) : 320;
                    break;
                }
            }
        }
    }

    // A test pattern is synthetic: no device to contend for, no second
    // network session to open, nothing to warm up.  It is the one source
    // type that can always be rendered on demand, so a disabled one should
    // still preview rather than telling the operator to enable and save
    // first just to see what "pinwheel" looks like.
    //
    // The page sends the pattern and size it currently has selected, which
    // may not be what is on disk yet.  Honouring that is the whole point of
    // a preview button: it answers "what will this look like" before the
    // operator commits, so an unsaved selection has to win over both the
    // saved config and whatever fppd happens to be running.
    $validPatterns = array('smpte', 'snow', 'black', 'white', 'red', 'green', 'blue',
                           'checkers-1', 'checkers-4', 'circular', 'smpte75',
                           'ball', 'bar', 'pinwheel', 'gradient');

    if ($srcType === 'videotestsrc') {
        $livePattern = $pattern;

        // Whitelisted rather than escaped: this is a GStreamer enum with a
        // known set of values, and the list is the same one the UI offers.
        // An unrecognised request falls back to the saved pattern instead of
        // silently rendering something the operator did not ask for.
        if (isset($_GET['pattern']) && in_array($_GET['pattern'], $validPatterns, true))
            $pattern = $_GET['pattern'];
        if (!in_array($pattern, $validPatterns, true))
            $pattern = 'smpte';

        // Unsaved dimensions matter too -- they set the preview's aspect.
        if (isset($_GET['srcw']) && intval($_GET['srcw']) > 0)
            $srcWidth = min(7680, intval($_GET['srcw']));
        if (isset($_GET['srch']) && intval($_GET['srch']) > 0)
            $srcHeight = min(4320, intval($_GET['srch']));

        // When the selection matches what is already running, prefer fppd's
        // live frame: it comes from one continuous pipeline, so the animated
        // patterns move exactly as they will in the real output.
        if ($pattern === $livePattern) {
            $jpeg = FetchFppdVideoPreview($id, $width);
            if ($jpeg !== false) {
                header('Content-Type: image/jpeg');
                header('Cache-Control: no-store');
                echo $jpeg;
                exit(0);
            }
        }

        // Preserve the source's own aspect ratio at the requested preview
        // width, matching what the running-source path produces.
        $h = ($srcWidth > 0) ? intval(round($width * $srcHeight / $srcWidth)) : $width;
        if ($h < 1)
            $h = 1;

        // Each request here is its own gst-launch, starting from frame zero,
        // so without help every poll returns a byte-identical image and even
        // a moving pattern looks frozen.
        //
        // Only three of videotestsrc's fifteen patterns actually move: ball,
        // snow, and smpte (which carries a noise block in one corner).  The
        // other twelve are static images by design -- there is nothing to
        // advance, and no reason to pay for extra frames.
        // All three animate off an internal frame counter that restarts with
        // every process, so vary how far into the stream we grab: multifilesink
        // overwrites, leaving the last buffer.  Tying the offset to a 10Hz
        // clock means consecutive polls advance one frame each, which is
        // exactly what the live path does at 10fps -- so the motion matches.
        //
        // videotestsrc does expose animation-mode=wall-time, but it only
        // drives 'ball' and runs it far faster than a 10fps poll can sample:
        // the ball teleported around the frame instead of tracking across it.
        //
        // The counter wraps every 24 frames (~2.4s), which costs one visible
        // jump per cycle.  Extending it is pure cost -- roughly 1.5ms per
        // extra frame, every request -- and this is a preview of a source
        // that is not running; enable it and the live path takes over with
        // genuinely continuous motion.
        $numBuffers = 2;
        if ($pattern === 'ball' || $pattern === 'snow' || $pattern === 'smpte')
            $numBuffers = 2 + (intval(floor(microtime(true) * 10)) % 24);

        $tmp = tempnam('/tmp', 'fppvidprev') . '.jpg';
        $cmd = 'timeout 5 gst-launch-1.0 -q'
             . ' videotestsrc num-buffers=' . $numBuffers
             . ' pattern=' . escapeshellarg($pattern)
             . ' ! video/x-raw,width=' . $width . ',height=' . $h . ',pixel-aspect-ratio=1/1'
             . ' ! videoconvert'
             . ' ! jpegenc quality=70'
             . ' ! multifilesink location=' . escapeshellarg($tmp) . ' 2>/dev/null';
        exec($cmd, $out, $ret);

        if (file_exists($tmp) && filesize($tmp) > 0) {
            header('Content-Type: image/jpeg');
            header('Cache-Control: no-store');
            readfile($tmp);
            unlink($tmp);
            exit(0);
        }
        if (file_exists($tmp))
            unlink($tmp);

        header('HTTP/1.1 503 Service Unavailable');
        header('Content-Type: application/json');
        echo json_encode(array('status' => 'error',
                               'message' => 'Could not render the "' . $pattern . '" test pattern.'));
        exit(0);
    }

    // Every other type: fppd's running pipeline is the only source of a
    // frame that reflects reality, so ask it first.
    $jpeg = FetchFppdVideoPreview($id, $width);
    if ($jpeg !== false) {
        header('Content-Type: image/jpeg');
        header('Cache-Control: no-store');
        echo $jpeg;
        exit(0);
    }

    // Not running.  Network sources would mean opening a second RTSP/HTTP
    // session, which is not what a preview button should quietly do, so only
    // a local capture device is grabbable from here.
    if ($srcType !== 'v4l2src' || $device === '' || !preg_match('#^/dev/video\d+$#', $device)) {
        header('HTTP/1.1 503 Service Unavailable');
        header('Content-Type: application/json');
        echo json_encode(array('status' => 'error',
                               'message' => 'No preview available. Enable and save the source, then retry.'));
        exit(0);
    }

    $tmp = tempnam('/tmp', 'fppvidprev') . '.jpg';
    // decodebin + videoscale for the same reason the capture pipeline needs
    // them: cameras hand back MJPEG or a native size we didn't ask for.
    // num-buffers=8 discards the first few frames, which are often black or
    // mid-auto-exposure on a freshly opened webcam.
    $cmd = 'timeout 8 gst-launch-1.0 -q'
         . ' v4l2src device=' . escapeshellarg($device) . ' num-buffers=8'
         . ' ! decodebin ! videoconvert ! videoscale'
         . ' ! video/x-raw,width=' . $width . ',pixel-aspect-ratio=1/1'
         . ' ! jpegenc quality=70'
         . ' ! multifilesink location=' . escapeshellarg($tmp) . ' 2>/dev/null';
    exec($cmd, $out, $ret);

    if (file_exists($tmp) && filesize($tmp) > 0) {
        header('Content-Type: image/jpeg');
        header('Cache-Control: no-store');
        readfile($tmp);
        unlink($tmp);
        exit(0);
    }
    if (file_exists($tmp))
        unlink($tmp);

    header('HTTP/1.1 503 Service Unavailable');
    header('Content-Type: application/json');
    echo json_encode(array('status' => 'error',
                           'message' => 'Could not read a frame from ' . $device .
                                        '. Check the device is connected and not in use.'));
    exit(0);
}

/////////////////////////////////////////////////////////////////////////////
// GET /api/pipewire/video/routing
// Returns a combined view of video input sources and video output groups
// with the current source assignment for each group.
function GetVideoRoutingMatrix()
{
    global $settings;

    $groupsFile = $settings['mediaDirectory'] . "/config/pipewire-video-groups.json";
    $sourcesFile = $settings['mediaDirectory'] . "/config/pipewire-video-input-sources.json";

    // Load video output groups
    $videoGroups = array();
    if (file_exists($groupsFile)) {
        $data = json_decode(file_get_contents($groupsFile), true);
        if (is_array($data) && isset($data['videoOutputGroups'])) {
            $videoGroups = $data['videoOutputGroups'];
        }
    }

    // Load video input sources
    $videoSources = array();
    if (file_exists($sourcesFile)) {
        $data = json_decode(file_get_contents($sourcesFile), true);
        if (is_array($data) && isset($data['videoInputSources'])) {
            $videoSources = $data['videoInputSources'];
        }
    }

    // Compute node names for sources
    $sourceSummary = array();
    foreach ($videoSources as $src) {
        if (!isset($src['enabled']) || !$src['enabled'])
            continue;
        $nameSlug = preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower(isset($src['name']) ? $src['name'] : 'source'));
        $nodeName = "fpp_video_src_" . $src['id'] . "_" . $nameSlug;
        $sourceSummary[] = array(
            'id' => intval($src['id']),
            'name' => isset($src['name']) ? $src['name'] : 'Source ' . $src['id'],
            'type' => isset($src['type']) ? $src['type'] : '',
            'pipeWireNodeName' => $nodeName,
        );
    }

    // Build group summaries with current assignment
    $groupSummary = array();
    foreach ($videoGroups as $grp) {
        if (!isset($grp['enabled']) || !$grp['enabled'])
            continue;
        $memberTypes = array();
        if (isset($grp['members']) && is_array($grp['members'])) {
            foreach ($grp['members'] as $m) {
                if (isset($m['type']))
                    $memberTypes[] = $m['type'];
            }
        }
        $groupSummary[] = array(
            'id' => intval($grp['id']),
            'name' => isset($grp['name']) ? $grp['name'] : 'Group ' . $grp['id'],
            'videoSource' => isset($grp['videoSource']) ? $grp['videoSource'] : '',
            'streamSlots' => isset($grp['streamSlots']) && is_array($grp['streamSlots']) ? array_values(array_map('intval', $grp['streamSlots'])) : array(),
            'memberTypes' => $memberTypes,
        );
    }

    return json(array(
        'videoSources' => $sourceSummary,
        'videoGroups' => $groupSummary,
    ));
}

/////////////////////////////////////////////////////////////////////////////
// POST /api/pipewire/video/routing
// Save video routing assignments (which source feeds which output group).
// Body: { "assignments": [{ "groupId": 1, "videoSource": "fpp_video_src_1_camera" }, ...] }
function SaveVideoRoutingMatrix()
{
    global $settings;
    $configFile = $settings['mediaDirectory'] . "/config/pipewire-video-groups.json";

    $body = json_decode(file_get_contents('php://input'), true);
    if (!$body || !isset($body['assignments']) || !is_array($body['assignments'])) {
        http_response_code(400);
        return json(array("status" => "error", "message" => "Missing assignments array"));
    }

    if (!file_exists($configFile)) {
        return json(array("status" => "error", "message" => "No video output groups configured"));
    }

    $data = json_decode(file_get_contents($configFile), true);
    if (!is_array($data) || !isset($data['videoOutputGroups'])) {
        return json(array("status" => "error", "message" => "Invalid video groups config"));
    }

    // Index assignments by group ID
    $assignmentMap = array();
    foreach ($body['assignments'] as $a) {
        $gid = intval($a['groupId']);
        $assignmentMap[$gid] = isset($a['videoSource']) ? $a['videoSource'] : '';
    }

    // Update each group's videoSource
    $updated = 0;
    $saved = pw_update_json_file($configFile, function (&$data) use ($assignmentMap, &$updated) {
        $updated = 0;
        if (!is_array($data) || !isset($data['videoOutputGroups']) || !is_array($data['videoOutputGroups'])) {
            return false;
        }
        foreach ($data['videoOutputGroups'] as &$grp) {
            $gid = isset($grp['id']) ? intval($grp['id']) : 0;
            if (isset($assignmentMap[$gid])) {
                $grp['videoSource'] = $assignmentMap[$gid];
                $updated++;
            }
        }
        unset($grp);
        return true;
    }, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES);
    if (!$saved)
        return pw_not_saved_response($configFile);
    GenerateBackupViaAPI('Video routing matrix was modified.');

    return json(array("status" => "OK", "message" => "$updated video group(s) updated"));
}

// ═══════════════════════════════════════════════════════════════════════════
// SIMPLE PIPEWIRE MODE — single sound card + single video output
// ═══════════════════════════════════════════════════════════════════════════
//
// The Simple PipeWire backend provides the same UI experience as the
// Hardware Direct backend (one AudioOutput card selector, one VideoOutput
// connector selector) while reusing the PipeWire/GStreamer runtime.
//
// On Apply, the user's AudioOutput/VideoOutput selections are translated
// into a single-group PipeWire audio config and a single-output PipeWire
// video config, then handed to ApplyPipeWireAudioGroups/Video via in-memory
// override data.  Advanced-mode JSON files (pipewire-audio-groups.json /
// pipewire-video-groups.json) are NOT touched, so users can switch back to
// Advanced mode without losing their custom configuration.
//
// Records of the synthesised configs are kept at:
//   $mediaDirectory/config/pipewire-audio-groups-simple.json
//   $mediaDirectory/config/pipewire-video-groups-simple.json
/////////////////////////////////////////////////////////////////////////////

/////////////////////////////////////////////////////////////////////////////
// Helper: Resolve an ALSA card number (e.g. "0", "1") to its stable
// ALSA card ID (read from /proc/asound/cardN/id).  Used by Simple PipeWire
// mode to translate the legacy AudioOutput numeric setting into the cardId
// string consumed by PipeWire audio groups.
function ResolveAlsaCardNumberToId($cardNum)
{
    $cardNum = (string) intval($cardNum);
    $idFile = "/proc/asound/card{$cardNum}/id";
    if (file_exists($idFile)) {
        $id = trim(@file_get_contents($idFile));
        if ($id !== '')
            return $id;
    }
    return '';
}

/////////////////////////////////////////////////////////////////////////////
// Build a single-group audio data structure from the AudioOutput setting.
// Returns an array shaped like the contents of pipewire-audio-groups.json.
function BuildSimpleAudioGroupsData($audioOutput)
{
    // $audioOutput is the persisted AudioOutput value (a stable ALSA card ID,
    // or a legacy numeric index). Normalize either form to a card ID.
    $cardId = NormalizeAudioOutputToCardId($audioOutput);
    if ($cardId === '') {
        return array("groups" => array());
    }

    return array(
        "groups" => array(
            array(
                "id" => 1,
                "name" => "Default",
                "enabled" => true,
                "channels" => 2,
                "volume" => 100,
                "activeGroup" => true,
                "members" => array(
                    array(
                        "cardId" => $cardId,
                        "channels" => 2,
                        "delayMs" => 0,
                        "volume" => 100,
                    ),
                ),
            ),
        ),
    );
}

/////////////////////////////////////////////////////////////////////////////
// Build a single-output video data structure from the VideoOutput setting.
// Returns an array shaped like pipewire-video-groups.json, or null if the
// VideoOutput value does not map to a real DRM connector (Disabled,
// --Default--, etc.) — in which case the video pipeline is skipped.
function BuildSimpleVideoGroupsData($videoOutput)
{
    if (empty($videoOutput) || $videoOutput === 'Disabled' || $videoOutput === '--Default--') {
        return array("videoOutputGroups" => array());
    }

    // Validate the connector exists; bail out if not (e.g. Composite-1 on
    // a board without that connector).
    $connectors = GetVideoConnectors();
    $found = false;
    foreach ($connectors as $c) {
        if ($c['connector'] === $videoOutput) {
            $found = true;
            break;
        }
    }
    if (!$found) {
        return array("videoOutputGroups" => array());
    }

    return array(
        "videoOutputGroups" => array(
            array(
                "id" => 1,
                "name" => "Default",
                "enabled" => true,
                "members" => array(
                    array(
                        "type" => "hdmi",
                        "connector" => $videoOutput,
                        "scaling" => "fit",
                    ),
                ),
            ),
        ),
    );
}

/////////////////////////////////////////////////////////////////////////////
// Apply the Simple PipeWire configuration derived from the AudioOutput and
// VideoOutput settings.  This is invoked automatically by the settings
// save handler whenever MediaBackend, AudioOutput, or VideoOutput changes
// while MediaBackend == 'pipewire-simple'.
//
// Returns a JSON-encoded status response (compatible with the existing
// /api/pipewire/audio/groups/apply contract).
function ApplyPipeWireSimpleConfig($skipRestart = false)
{
    global $settings;

    // No graph to apply to: it would write config files, stop playback and
    // restart fppd for nothing.
    if (PlatformHasNoPipeWire()) {
        return PipeWireNotSupportedHere();
    }

    // The card this boot actually plays on: routing Simple mode to a selected
    // HDMI card that had no display at boot would send the audio nowhere.
    $audioOutput = EffectiveAudioOutput(isset($settings['AudioOutput']) ? $settings['AudioOutput'] : '0');
    $videoOutput = isset($settings['VideoOutput']) ? $settings['VideoOutput'] : '';

    $audioData = BuildSimpleAudioGroupsData($audioOutput);
    $videoData = BuildSimpleVideoGroupsData($videoOutput);

    // Persist a record of the synthesised config so the boot-time apply
    // (and any future debugging) can see what Simple mode produced.
    $audioRecord = $settings['mediaDirectory'] . "/config/pipewire-audio-groups-simple.json";
    $videoRecord = $settings['mediaDirectory'] . "/config/pipewire-video-groups-simple.json";
    @file_put_contents($audioRecord, json_encode($audioData, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES));
    @file_put_contents($videoRecord, json_encode($videoData, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES));

    // Apply audio first (restarts pipewire services unless $skipRestart), then video.
    // Both functions accept an in-memory override and skip writing to the
    // advanced-mode JSON files when invoked this way.
    ob_start();
    ApplyPipeWireAudioGroups($audioData, $skipRestart);
    ob_end_clean();

    ob_start();
    ApplyPipeWireVideoGroups($videoData);
    ob_end_clean();

    $cardId = NormalizeAudioOutputToCardId($audioOutput);
    return json(array(
        "status" => "OK",
        "message" => "Simple PipeWire config applied",
        "audioCardId" => $cardId,
        "videoConnector" => $videoOutput,
    ));
}
