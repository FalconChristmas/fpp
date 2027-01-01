<?php
// Long-running per-host MultiSync jobs (FPP upgrade, OS upgrade, file copies,
// branch changes), run side by side inside ONE request.
//
// Why: over plain http a browser holds at most 6 connections per host, and that
// pool is shared by every tab on the host. One long streaming request per
// remote system used all 6 for the whole of a fleet upgrade, so the page's own
// status polls -- and any other tab open on this FPP -- queued until an upgrade
// finished. Here the browser sends one request listing every job; this side
// runs them concurrently and multiplexes their output onto that one response.
//
// Wire format (application/x-ndjson), one JSON object per line:
//   {"id":"<job id>","out":"<text>"}         output from that job
//   {"id":"<job id>","done":true,"ok":bool}  the job finished
//   {"end":true}                             every job has finished
//
// A job type is a generator function (array $job, callable $out) registered in
// RemoteJobTypes(). It yields steps -- RemoteJobHttp, RemoteJobCommand,
// RemoteJobSleep -- and gets the finished step back as the value of the yield,
// so a job reads as straight-line code while the runner keeps every job's
// steps moving in a single curl_multi / stream_select loop. It returns true on
// success. Sub-steps compose with "yield from".

/** An HTTP request. The runner fills in the result fields. */
class RemoteJobHttp
{
    public $url;
    public $connectTimeoutMs = 3000;
    public $timeout = 0;        // whole-transfer limit in seconds, 0 = none
    public $answerTimeout = 0;  // seconds from sending it until the answer has to start, 0 = no limit
    public $postFields = null;  // array => multipart POST (CURLFile for uploads), '' => empty POST
    public $stream = true;      // true: body goes to the job's output; false: to $body
    public $progress = null;    // callable(dlTotal, dlNow, ulTotal, ulNow)
    public $onData = null;      // callable(string), also given each chunk of the body as it arrives

    public $httpCode = 0;       // 0 = no response at all
    public $errno = 0;          // CURLE_* of the transfer
    public $error = '';
    public $unanswered = false; // ended by $answerTimeout: the remote may still act on the request
    public $body = '';

    public function __construct($url)
    {
        $this->url = $url;
    }
}

/** A shell command; stdout and stderr go to the job's output. */
class RemoteJobCommand
{
    public $command;
    public $exitCode = -1;

    public function __construct($command)
    {
        $this->command = $command;
    }
}

class RemoteJobSleep
{
    public $seconds;

    public function __construct($seconds)
    {
        $this->seconds = $seconds;
    }
}

class RemoteJobRunner
{
    private $jobs = array();     // id => state
    private $order = array();    // ids, in the order they were added
    private $maxParallel;
    private $mh;
    private $curl = array();     // spl_object_id(handle) => [id, step, handle, when it was sent]
    private $procs = array();    // id => [proc, pipe]
    private $outBuf = array();   // id => text not yet emitted
    private $utf8Carry = array();// id => bytes of a split UTF-8 sequence
    private $lastEmit = 0;

    public function __construct($maxParallel = 0)
    {
        $this->maxParallel = $maxParallel;
        $this->mh = curl_multi_init();
    }

    /**
     * $after names a job that must finish successfully first; if it fails,
     * this one is skipped (and reported as failed).
     */
    public function add($id, Generator $gen, $after = null)
    {
        $this->jobs[$id] = array('gen' => $gen, 'after' => $after, 'state' => 'pending', 'ok' => false, 'wakeAt' => 0, 'queued' => false);
        $this->order[] = $id;
        $this->outBuf[$id] = '';
        $this->utf8Carry[$id] = '';
    }

    public function output($id, $text)
    {
        $this->outBuf[$id] .= $text;
    }

    public function run()
    {
        while ($this->hasUnfinished()) {
            $this->startReady();

            if (count($this->curl)) {
                $now = hrtime(true); // before reading: an answer may have waited while a name was looked up
                do {
                    $rc = curl_multi_exec($this->mh, $running);
                } while ($rc == CURLM_CALL_MULTI_PERFORM);
                while (($info = curl_multi_info_read($this->mh)) !== false) {
                    $this->httpDone($info['handle'], $info['result']);
                }
                $this->endUnanswered($now);
            }

            foreach ($this->order as $id) {
                $job = &$this->jobs[$id];
                if ($job['state'] == 'sleeping' && microtime(true) >= $job['wakeAt']) {
                    $job['state'] = 'running';
                    $this->advance($id, $job['step']);
                }
                unset($job);
            }

            $this->flushOutput();
            if (microtime(true) - $this->lastEmit > 30) {
                // A bare newline, which the client skips. Keeps the response
                // alive under Apache's ProxyTimeout while every job is quiet,
                // e.g. rsync partway through one large video.
                echo "\n";
                flush();
                $this->lastEmit = microtime(true);
            }
            $this->wait();
        }
        $this->flushOutput();
        curl_multi_close($this->mh);
        $this->emit(array('end' => true));
    }

    private function hasUnfinished()
    {
        foreach ($this->jobs as $job) {
            if ($job['state'] != 'done') {
                return true;
            }
        }
        return false;
    }

    private function startReady()
    {
        $active = 0;
        foreach ($this->jobs as $job) {
            if ($job['state'] == 'running' || $job['state'] == 'sleeping') {
                $active++;
            }
        }
        foreach ($this->order as $id) {
            $job = $this->jobs[$id];
            if ($job['state'] != 'pending') {
                continue;
            }
            $after = $job['after'];
            if ($after !== null && isset($this->jobs[$after])) {
                if ($this->jobs[$after]['state'] != 'done') {
                    continue;
                }
                if (!$this->jobs[$after]['ok']) {
                    $this->output($id, "Skipped: a system this one depends on failed.\n");
                    $this->finish($id, false);
                    continue;
                }
            }
            if ($this->maxParallel > 0 && $active >= $this->maxParallel) {
                if (!$job['queued']) {
                    $this->jobs[$id]['queued'] = true;
                    $this->output($id, "Queued: updating " . $this->maxParallel . " systems at a time.\n");
                }
                continue;
            }
            $this->jobs[$id]['state'] = 'running';
            $active++;
            try {
                $this->handleYield($id, $job['gen']->current());
            } catch (Throwable $e) {
                $this->fail($id, $e);
            }
        }

        // Nothing running and nothing could start: the rest wait on each other.
        if ($active == 0) {
            foreach ($this->order as $id) {
                if ($this->jobs[$id]['state'] == 'pending') {
                    $this->output($id, "Skipped: circular dependency between jobs.\n");
                    $this->finish($id, false);
                }
            }
        }
    }

    /** Send a finished step's result back into its job and run to the next step. */
    private function advance($id, $step)
    {
        try {
            $this->handleYield($id, $this->jobs[$id]['gen']->send($step));
        } catch (Throwable $e) {
            $this->fail($id, $e);
        }
    }

    private function handleYield($id, $step)
    {
        $gen = $this->jobs[$id]['gen'];
        if (!$gen->valid()) {
            $this->finish($id, $gen->getReturn() === true);
        } elseif ($step instanceof RemoteJobHttp) {
            $this->startHttp($id, $step);
        } elseif ($step instanceof RemoteJobCommand) {
            $this->startCommand($id, $step);
        } elseif ($step instanceof RemoteJobSleep) {
            $this->jobs[$id]['state'] = 'sleeping';
            $this->jobs[$id]['step'] = $step;
            $this->jobs[$id]['wakeAt'] = microtime(true) + $step->seconds;
        } else {
            throw new LogicException('job yielded something that is not a step');
        }
    }

    private function fail($id, Throwable $e)
    {
        $this->output($id, "\nERROR: " . $e->getMessage() . "\n");
        $this->finish($id, false);
    }

    private function finish($id, $ok)
    {
        $this->jobs[$id]['state'] = 'done';
        $this->jobs[$id]['ok'] = $ok;
        $this->flushOutput($id, true);
        $this->emit(array('id' => $id, 'done' => true, 'ok' => $ok));
    }

    private function startHttp($id, RemoteJobHttp $step)
    {
        $runner = $this;
        $ch = curl_init($step->url);
        // To the addresses the host was judged by, not a fresh lookup.
        if (!RemotePeerPinCurl($ch, $step->url)) {
            curl_close($ch);
            throw new RuntimeException('invalid host');
        }
        // Never follow: a peer could redirect the request back to loopback,
        // which IsRemotePeerHost() keeps out of the URL itself.
        curl_setopt($ch, CURLOPT_FOLLOWLOCATION, false);
        curl_setopt($ch, CURLOPT_CONNECTTIMEOUT_MS, $step->connectTimeoutMs);
        // A remote that reboots or loses power without closing the connection
        // would leave the job waiting forever.  A busy one that is only quiet
        // still answers these, however long its build takes.
        curl_setopt($ch, CURLOPT_TCP_KEEPALIVE, 1);
        curl_setopt($ch, CURLOPT_TCP_KEEPIDLE, 30);
        curl_setopt($ch, CURLOPT_TCP_KEEPINTVL, 10);
        if ($step->timeout > 0) {
            curl_setopt($ch, CURLOPT_TIMEOUT, $step->timeout);
        }
        curl_setopt($ch, CURLOPT_WRITEFUNCTION, function ($ch, $data) use ($runner, $id, $step) {
            if ($step->stream) {
                $runner->output($id, $data);
            } else {
                $step->body .= $data;
            }
            if ($step->onData !== null) {
                ($step->onData)($data);
            }
            return strlen($data);
        });
        if ($step->postFields !== null) {
            curl_setopt($ch, CURLOPT_POST, true);
            curl_setopt($ch, CURLOPT_POSTFIELDS, $step->postFields);
        }
        if ($step->progress !== null) {
            $progress = $step->progress;
            curl_setopt($ch, CURLOPT_NOPROGRESS, false);
            curl_setopt($ch, defined('CURLOPT_XFERINFOFUNCTION') ? CURLOPT_XFERINFOFUNCTION : CURLOPT_PROGRESSFUNCTION, function ($ch, $dlTotal, $dlNow, $ulTotal, $ulNow) use ($progress) {
                $progress($dlTotal, $dlNow, $ulTotal, $ulNow);
                return 0;
            });
        }
        curl_multi_add_handle($this->mh, $ch);
        $this->curl[spl_object_id($ch)] = array($id, $step, $ch, 0);
    }

    /** End the requests whose answer had not started by $now and is overdue. */
    private function endUnanswered($now)
    {
        foreach ($this->curl as $key => list(, $step, $ch, $sent)) {
            if ($step->answerTimeout == 0 || curl_getinfo($ch, CURLINFO_RESPONSE_CODE) != 0) {
                continue;
            }
            if ($sent == 0) {
                if (curl_getinfo($ch, CURLINFO_PRETRANSFER_TIME) > 0) { // connected; that has its own limit
                    $this->curl[$key][3] = hrtime(true);
                }
            } elseif ($now - $sent >= $step->answerTimeout * 1e9) {
                $step->unanswered = true;
                $this->httpDone($ch, CURLE_OPERATION_TIMEDOUT);
            }
        }
    }

    private function httpDone($ch, $result)
    {
        $key = spl_object_id($ch);
        list($id, $step) = $this->curl[$key];
        unset($this->curl[$key]);

        $step->errno = $result;
        $step->error = $result ? curl_strerror($result) : '';
        $step->httpCode = curl_getinfo($ch, CURLINFO_RESPONSE_CODE);
        curl_multi_remove_handle($this->mh, $ch);

        $this->advance($id, $step);
    }

    private function startCommand($id, RemoteJobCommand $step)
    {
        $spec = array(0 => array('file', '/dev/null', 'r'), 1 => array('pipe', 'w'), 2 => array('redirect', 1));
        $proc = proc_open($step->command, $spec, $pipes);
        if (!is_resource($proc)) {
            $this->output($id, "ERROR: could not run command\n");
            $this->advance($id, $step);
            return;
        }
        stream_set_blocking($pipes[1], false);
        $this->procs[$id] = array($proc, $pipes[1], $step);
    }

    private function readCommands(array $readable)
    {
        foreach ($this->procs as $id => $p) {
            list($proc, $pipe, $step) = $p;
            if (!in_array($pipe, $readable, true)) {
                continue;
            }
            $data = fread($pipe, 65536);
            if ($data !== false && $data !== '') {
                $this->output($id, $data);
            }
            if (feof($pipe)) {
                fclose($pipe);
                unset($this->procs[$id]);
                $step->exitCode = proc_close($proc);
                $this->advance($id, $step);
            }
        }
    }

    /** Block until something can make progress, or 100ms. */
    private function wait()
    {
        $pipes = array();
        foreach ($this->procs as $p) {
            $pipes[] = $p[1];
        }
        $haveCurl = count($this->curl) > 0;

        if ($haveCurl) {
            if (curl_multi_select($this->mh, count($pipes) ? 0.05 : 0.1) == -1) {
                usleep(20000);
            }
        }
        if (count($pipes)) {
            $read = $pipes;
            $write = null;
            $except = null;
            if (@stream_select($read, $write, $except, 0, $haveCurl ? 0 : 100000) > 0) {
                $this->readCommands($read);
            }
        } elseif (!$haveCurl) {
            usleep(100000); // only sleeping jobs (or none) left
        }
    }

    /**
     * Emit buffered output, one event per job per loop pass. A multi-byte
     * UTF-8 character split across reads is held back until it is whole, so
     * json_encode never sees half a character.
     */
    private function flushOutput($onlyId = null, $final = false)
    {
        foreach ($this->outBuf as $id => $text) {
            if ($onlyId !== null && $id !== $onlyId) {
                continue;
            }
            $text = $this->utf8Carry[$id] . $text;
            $this->outBuf[$id] = '';
            $this->utf8Carry[$id] = '';
            if (!$final) {
                $cut = RemoteJobUtf8CompleteLength($text);
                $this->utf8Carry[$id] = substr($text, $cut);
                $text = substr($text, 0, $cut);
            }
            if ($text !== '') {
                $this->emit(array('id' => $id, 'out' => $text));
            }
        }
    }

    private function emit(array $event)
    {
        echo json_encode($event, JSON_UNESCAPED_SLASHES | JSON_INVALID_UTF8_SUBSTITUTE) . "\n";
        flush();
        $this->lastEmit = microtime(true);
    }
}

/** Length of $s up to (not including) a trailing incomplete UTF-8 sequence. */
function RemoteJobUtf8CompleteLength($s)
{
    $len = strlen($s);
    for ($i = 1; $i <= 3 && $i <= $len; $i++) {
        $c = ord($s[$len - $i]);
        if (($c & 0xC0) == 0x80) {
            continue; // continuation byte, keep looking for the lead byte
        }
        $need = ($c >= 0xF0) ? 4 : (($c >= 0xE0) ? 3 : (($c >= 0xC0) ? 2 : 1));
        return ($need > $i) ? $len - $i : $len;
    }
    return $len;
}

function RemoteJobValidHost($host)
{
    return IsRemotePeerHost($host);
}

function RemoteJobURL($host, $path)
{
    return 'http://' . fppUrlHostPort($host) . $path;
}

/**
 * How long a remote has to start answering.  The pages that update it all send
 * a line before any slow work, so even a very busy one needs only a few
 * seconds.  After that they can be quiet for many minutes (git, apt, a long
 * compile), which has no limit.
 */
define('REMOTE_JOB_ANSWER_SECONDS', 60);

/**
 * A request to one of the remote's API routes that change state
 * (docs/DEPRECATED.md): POST, which FPP 11 will require, then GET when the
 * remote is older than 10.3 and answers the POST 404 or 405.  Not streamed.
 */
function RemoteJobAction($host, $path, $timeout = REMOTE_JOB_ANSWER_SECONDS)
{
    foreach (array('', null) as $postFields) {
        $req = new RemoteJobHttp(RemoteJobURL($host, $path));
        $req->postFields = $postFields;
        $req->timeout = $timeout;
        $req->stream = false;
        $req = yield $req;
        if ($req->httpCode != 404 && $req->httpCode != 405) {
            break;
        }
    }
    return $req;
}

/**
 * The job's validated host, followed by its "fallback" host if it has one.  A
 * generator, so the fallback is only looked up once the first host has given no
 * answer: every job waits while a name is looked up, for up to 3 s.
 */
function RemoteJobHosts(array $job)
{
    $hosts = array();
    foreach (array('ip', 'fallback') as $key) {
        if (isset($job[$key]) && RemoteJobValidHost($job[$key]) && !in_array($job[$key], $hosts, true)) {
            $hosts[] = $job[$key];
            yield $job[$key];
        }
    }
}

define('REMOTE_JOB_OK', 0);
define('REMOTE_JOB_FAILED', 1);
define('REMOTE_JOB_NO_RESPONSE', 2);

/**
 * Whether a line of a remote upgrade page's output reports that the upgrade
 * failed: once streaming the page answers 200, so a failure shows only in the
 * text.  Matches what every FPP since 9.5 prints:
 *   "Upgrade FAILED." / "===== Upgrade Failed ====="  manualUpdate.php
 *   "FPP UPGRADE FAILED"                              upgradeOS.php
 *   "Can not access ..., unable to pull git updates"  scripts/git_pull, which
 *       before this version exited 0 there and so ended "Upgrade Complete"
 *       without having updated anything.
 *   "Another FPP update is already running"           update lock (older FPP: 200)
 */
function RemoteJobIsFailureLine($line)
{
    $line = trim($line);
    return preg_match('/^(=====\s*)?(FPP\s+)?Upgrade\s+Failed\b/i', $line)
        || strpos($line, 'unable to pull git updates') !== false
        || preg_match('/^Another FPP update is already running\b/', $line);
}

/**
 * Stream a remote "wrapped" page (manualUpdate.php, upgradeOS.php) into the
 * job's output, failing the job if the page reports a failure.  A connection
 * that drops after the page started answering is not itself a failure: an
 * upgrade can restart the remote's web server, and an older FPP's OS upgrade
 * reboots before it closes the response.  After one, an FPP upgrade
 * ($isUpgrade) passes only if the remote says it finished.
 */
function RemoteJobStreamPage($host, $path, callable $out, $isUpgrade)
{
    $before = $isUpgrade ? (yield from RemoteJobUpdateActivity($host)) : array();
    $failed = false;
    $partial = '';
    $req = new RemoteJobHttp(RemoteJobURL($host, $path));
    $req->postFields = ''; // the pages change state; any FPP takes them by POST
    $req->answerTimeout = REMOTE_JOB_ANSWER_SECONDS;
    $req->onData = function ($data) use (&$failed, &$partial) {
        $lines = explode("\n", $partial . $data);
        $partial = array_pop($lines);
        foreach ($lines as $line) {
            if (RemoteJobIsFailureLine($line)) {
                $failed = true;
            }
        }
    };
    $r = yield $req;
    if ($partial !== '' && RemoteJobIsFailureLine($partial)) {
        $failed = true;
    }
    if ($r->unanswered) {
        // Not REMOTE_JOB_NO_RESPONSE, which would send the fallback host, the
        // same system, a second upgrade: it may still start this one.
        $out("ERROR: $host took the request but did not answer within {$r->answerTimeout} seconds.\n");
        if (!$isUpgrade) {
            $out("\nFAILED on $host: it may still start the upgrade.  Check it in a few minutes.\n");
            return REMOTE_JOB_FAILED;
        }
        if (!(yield from RemoteJobUpgradeFinished($host, $before, $out, true))) {
            return REMOTE_JOB_FAILED;
        }
        $out("\nDone\n");
        return REMOTE_JOB_OK;
    }
    if ($r->httpCode == 0) {
        $out("ERROR: no response from $host: {$r->error}\n");
        return REMOTE_JOB_NO_RESPONSE;
    }
    if ($r->httpCode >= 400) {
        $out("\nERROR: $host returned HTTP {$r->httpCode}\n");
        return REMOTE_JOB_FAILED;
    }
    if ($r->errno != 0) {
        $out("\nLost the connection to $host before it finished ({$r->error}).\n");
    }
    if ($failed) {
        $out("\nFAILED on $host, see above\n");
        return REMOTE_JOB_FAILED;
    }
    if ($r->errno != 0) {
        if (!$isUpgrade) {
            $out("It may be rebooting.  Check that it comes back on the new version.\n");
        } elseif (!(yield from RemoteJobUpgradeFinished($host, $before ?? array(), $out))) {
            return REMOTE_JOB_FAILED;
        }
    }
    $out("\nDone\n");
    return REMOTE_JOB_OK;
}

/**
 * The remote's /api/system/updateActivity (FPP 10.3 on): array() from an older
 * FPP, which has none, and null if the remote didn't say.
 */
function RemoteJobUpdateActivity($host)
{
    $r = new RemoteJobHttp(RemoteJobURL($host, '/api/system/updateActivity'));
    $r->timeout = 10;
    $r->stream = false;
    $r = yield $r;
    if ($r->httpCode == 404) {
        return array();
    }
    $activity = json_decode($r->body, true);
    return is_array($activity) && isset($activity['runId']) ? $activity : null;
}

/**
 * After a lost connection, or no answer ($unanswered): wait for the remote's
 * upgrade to end, and return whether it worked.  $before is what the remote
 * said before this one, its last run being all it still knows of if it lost
 * power before logging this one; null if it didn't say then either.
 */
function RemoteJobUpgradeFinished($host, ?array $before, callable $out, $unanswered = false)
{
    $out("Checking whether the upgrade finished:\n");
    $endTime = time() + 60;
    $giveUp = time() + 3 * 3600; // a hung fetch must not hold up the systems waiting on this one
    while (time() < $endTime) {
        if (time() >= $giveUp) {
            $out("\nFAILED on $host: it was still upgrading after 3 hours.  Open its FPP page to check it.\n");
            return false;
        }
        $out('.');
        $activity = yield from RemoteJobUpdateActivity($host);
        if (!empty($activity['inProgress'])) {
            $endTime = time() + 60; // 60 s without an answer, not 60 s in total
            $before = $before ?? $activity;
        } elseif (!empty($activity)) {
            if ($before === null) {
                break; // its last run may be an older one
            }
            // A run cut off without a reboot gives the next one its runId.
            $newRun = $activity['runId'] !== ($before['runId'] ?? '')
                || !empty($before['stale']) || !empty($before['inProgress']);
            if ($activity['runId'] !== '' && $newRun && empty($activity['stale'])
                && empty($activity['failed']) && !empty($activity['fppdBinaryExists'])) {
                return true;
            }
            $out("\nFAILED on $host: " . ($unanswered && !$newRun
                ? "it has not started the upgrade, but it still may.  Check it in a few minutes.\n"
                : "the upgrade failed or did not finish.  Open its FPP page to see why, then try again.\n"));
            return false;
        }
        yield new RemoteJobSleep(5);
    }
    $out("\nFAILED on $host: could not check whether the upgrade finished.  It may still be working.  Check it in a few minutes.\n");
    return false;
}

/** Try the page on each of the job's hosts until one answers. */
function RemoteJobStreamPageAnyHost(array $job, $label, $path, callable $out, $isUpgrade = false)
{
    $rc = null;
    foreach (RemoteJobHosts($job) as $host) {
        $out("$label @ $host\n");
        $rc = yield from RemoteJobStreamPage($host, $path, $out, $isUpgrade);
        if ($rc != REMOTE_JOB_NO_RESPONSE) {
            return $rc == REMOTE_JOB_OK;
        }
    }
    if ($rc === null) {
        $out("ERROR: invalid host\n");
    }
    return false;
}

function RemoteJobUpgrade(array $job, callable $out)
{
    return yield from RemoteJobStreamPageAnyHost($job, 'Upgrading FPP', '/manualUpdate.php?wrapped=1', $out, true);
}

function RemoteJobUpgradeOS(array $job, callable $out)
{
    $os = isset($job['os']) ? $job['os'] : '';
    if (!is_string($os) || $os === '' || $os !== basename($os)) {
        $out("ERROR: invalid OS upgrade file\n");
        return false;
    }
    return yield from RemoteJobStreamPageAnyHost($job, 'Upgrading OS', '/upgradeOS.php?wrapped=1&os=' . rawurlencode($os), $out);
}

/** The media directories the MultiSync "Copy Files" settings select. */
function MultiSyncCopyDirs()
{
    global $settings;

    $dirs = array();
    if (!isset($settings['MultiSyncCopySequences']) || $settings['MultiSyncCopySequences'] == 1) {
        $dirs[] = 'sequences';
    }
    $optional = array(
        'MultiSyncCopyEffects' => 'effects',
        'MultiSyncCopyVideos' => 'videos',
        'MultiSyncCopyImages' => 'images',
        'MultiSyncCopyEvents' => 'events',
        'MultiSyncCopyScripts' => 'scripts',
        'MultiSyncCopyMusic' => 'music',
    );
    foreach ($optional as $setting => $dir) {
        if (isset($settings[$setting]) && $settings[$setting] == 1) {
            $dirs[] = $dir;
        }
    }
    return $dirs;
}

/** rsync the selected media directories to the remote's rsync daemon. */
function RemoteJobCopyFiles(array $job, callable $out)
{
    global $settings, $fppHome;

    $ip = RemoteJobHosts($job)->current();
    if ($ip === null) {
        $out("ERROR: invalid host\n");
        return false;
    }

    $dirs = MultiSyncCopyDirs();
    if (!count($dirs)) {
        $out("You do not have any files set to be copied.  Please select which file types you wish to copy to the remote systems.\n");
        return false;
    }

    $out("Syncing files to remote FPP system at $ip\n");
    $ok = true;
    foreach ($dirs as $dir) {
        $out("==================================================================================\n");
        $out("Syncing $dir dir to $ip\n");
        $compress = "";
        if ($dir == "sequences" && isset($settings['CompressMultiSyncTransfers']) && $settings['CompressMultiSyncTransfers'] == "1") {
            $compress = "-z";
        }
        $src = escapeshellarg($fppHome . "/media/" . $dir . "/");
        // rsync resolves a name itself; give it the address that was judged.
        $dest = escapeshellarg(RemotePeerConnectHost($ip) . "::media/" . $dir . "/");
        // --contimeout: a remote that is down or dropping packets would
        // otherwise hold the job for the whole TCP connect timeout (about two
        // minutes on Linux) per directory before rsync gave up.
        $command = "rsync -rtDlv --modify-window=1 --contimeout=15 $compress --stats $src $dest 2>&1";
        $out("Command: $command\n");
        $out("----------------------------------------------------------------------------------\n");
        $r = yield new RemoteJobCommand($command);
        if ($r->exitCode != 0) {
            $out("\nERROR: rsync exited with status {$r->exitCode}\n");
            $ok = false;
        }
        $out("\n");
    }
    $out($ok ? "Sync Complete.\n" : "Sync finished with errors.\n");
    return $ok;
}

/** Upload files from a local media directory to the remote, one after another. */
function RemoteJobPushFiles(array $job, callable $out)
{
    $host = RemoteJobHosts($job)->current();
    if ($host === null) {
        $out("ERROR: invalid host\n");
        return false;
    }

    // Media only.  GetDirSetting() also maps config, logs, backups and crashes,
    // whose files (.htpasswd, authorized_keys, backups holding settings) must
    // not be sent to whatever host the request names.
    $dirKey = isset($job['dir']) ? strtolower((string) $job['dir']) : '';
    $mediaDirs = array('uploads', 'sequences', 'music', 'videos', 'images', 'effects', 'scripts', 'playlists');
    $dir = in_array($dirKey, $mediaDirs, true) ? GetDirSetting($dirKey) : "";
    if ($dir == "") {
        $out("ERROR: invalid directory\n");
        return false;
    }
    $files = (isset($job['files']) && is_array($job['files'])) ? $job['files'] : array();

    $ok = true;
    foreach ($files as $name) {
        $filename = sanitizeFilename($name);
        $fullPath = "$dir/$filename";
        if (!file_exists($fullPath)) {
            $out("ERROR: file not found - $fullPath\n");
            $ok = false;
            continue;
        }

        $out("Uploading $fullPath to $host...\n");
        $up = new RemoteJobHttp(RemoteJobURL($host, '/jqupload.php'));
        $up->connectTimeoutMs = 10000;
        $up->timeout = 86400;
        $up->stream = false;
        $up->postFields = array('myfile' => new CURLFile(realpath($fullPath)));
        $nextReport = time() + 1;
        $up->progress = function ($dlTotal, $dlNow, $ulTotal, $ulNow) use (&$nextReport, $out, $filename) {
            if (time() < $nextReport) {
                return;
            }
            $nextReport = time() + 2;
            $out($ulTotal > 0 ? "Progress($filename): " . intval($ulNow / $ulTotal * 100) . "%\n" : "Finding Remote Host\n");
        };
        $up = yield $up;
        if ($up->errno != 0 || $up->httpCode >= 400 || $up->httpCode == 0) {
            $out("ERROR sending $filename: " . ($up->errno ? $up->error : "HTTP {$up->httpCode}") . "\n");
            $ok = false;
            continue;
        }
        $out("Complete:" . $up->body . "\n");

        // Uploads land in the remote's upload dir; this files them where they belong.
        $mv = yield from RemoteJobAction($host, '/api/file/move/' . rawurlencode($filename), 10);
        $status = json_decode($mv->body, true);
        if (is_array($status) && ($status['status'] ?? '') == 'Invalid Directory' && ($status['dir'] ?? '') == 'move') {
            // Older than 10.3: its POST /api/file/:DirName/:Name took the
            // POST as an upload to a directory named "move" and wrote nothing.
            $mv = new RemoteJobHttp(RemoteJobURL($host, '/api/file/move/' . rawurlencode($filename)));
            $mv->timeout = 10;
            $mv->stream = false;
            $mv = yield $mv;
            $status = json_decode($mv->body, true);
        }
        if ($mv->errno != 0 || $mv->httpCode >= 400 || $mv->httpCode == 0) {
            $out("ERROR finalizing copied file on remote\n");
            $ok = false;
        } elseif (is_array($status) && isset($status['status']) && $status['status'] != 'OK') {
            $out("ERROR finalizing copied file on remote: {$status['status']}\n");
            $ok = false;
        } else {
            $out("File Copy Complete\n");
        }
    }
    return $ok;
}

/** A field of the remote's /api/system/info, '' if it can't be read. */
function RemoteJobSystemInfo($host, $field)
{
    $r = new RemoteJobHttp(RemoteJobURL($host, '/api/system/info'));
    $r->timeout = 30;
    $r->stream = false;
    $r = yield $r;
    $info = json_decode($r->body, true);
    return is_array($info) && isset($info[$field]) && is_string($info[$field]) ? $info[$field] : '';
}

/** Switch the remote to another git branch, then wait for its fppd to come back. */
function RemoteJobChangeBranch(array $job, callable $out)
{
    $ip = RemoteJobHosts($job)->current();
    if ($ip === null) {
        $out("ERROR: invalid host\n");
        return false;
    }

    // Same rules as changebranch.php on the remote.
    $branch = isset($job['branch']) ? $job['branch'] : '';
    if (!is_string($branch) || !preg_match('/^[A-Za-z0-9_.\/-]+$/', $branch) || strpos($branch, '..') !== false || $branch[0] === '-') {
        $out("ERROR: Invalid branch '$branch'\n");
        return false;
    }
    $remote = isset($job['remote']) && is_string($job['remote']) && preg_match('/^[a-zA-Z0-9_-]+$/', $job['remote']) ? $job['remote'] : 'origin';

    $out("Changing branch @$ip to $branch (remote: $remote)\n");

    // FPP before 10.1 stops fppd for the switch in a way systemd undoes, which
    // can leave the old fppd running: stop it properly first.  A later one is
    // left to stop its own once it has accepted the switch, and so is one whose
    // version can't be read.  Master had the fix (d7f7ea0c2) from
    // 10.x-master-1412, the count being git describe's past that tag.
    $version = yield from RemoteJobSystemInfo($ip, 'Version');
    $stopped = preg_match('/^v?(\d+)\.(\d+)/', $version, $m)
        ? $m[1] < 10 || ($m[1] == 10 && $m[2] == 0)
        : preg_match('/^(\d+)\.x(-master-(\d+))?/', $version, $m) && ($m[1] < 10 || ($m[1] == 10 && isset($m[3]) && $m[3] < 1412));
    if ($stopped) {
        yield from RemoteJobAction($ip, '/api/system/fppd/stop');
    }

    $r = new RemoteJobHttp(RemoteJobURL($ip, '/changebranch.php?branch=' . urlencode($branch) . '&remote=' . urlencode($remote)));
    $r->postFields = '';
    $r->answerTimeout = REMOTE_JOB_ANSWER_SECONDS;
    // The page answers 200 whatever happens, so a failure shows only in the end
    // of its text.  An older FPP reports only an unknown branch and, from 10.3,
    // a failed build; 9.5 also puts a <script> in front of each line.
    $tail = '';
    $r->onData = function ($data) use (&$tail) {
        $tail = substr($tail . $data, -8192);
    };
    $r = yield $r;
    if ($r->httpCode == 0) {
        $out($r->unanswered
            ? "\nFAILED on $ip: it took the request but did not answer within {$r->answerTimeout} seconds.  It may still switch.  Check it in a few minutes.\n"
            : "ERROR: no response from $ip: {$r->error}\n");
        if ($stopped) {
            yield from RemoteJobAction($ip, '/api/system/fppd/restart', 10);
        }
        return false;
    }
    $ok = true;
    if ($r->httpCode >= 400) {
        $out($r->httpCode == 409
            ? "\nFAILED on $ip: it is busy with another update.  Wait for it to finish, then try again.\n"
            : "\nFAILED on $ip: it did not accept the change (HTTP {$r->httpCode}).  Check the branch name, then try again.\n");
        $ok = false;
    } elseif (preg_match('/^(?:<script>[^<]*<\/script>)?(Branch change FAILED\b|Invalid Branch Name:|ERROR: build failed\b)/m', $tail, $m)) {
        $out("\nFAILED on $ip, see above\n");
        $ok = false;
    }
    if ($r->httpCode >= 400 || (!$ok && $m[1] === 'Invalid Branch Name:')) {
        if (!$stopped) {
            return false; // refused, with its fppd left running
        }
        yield from RemoteJobAction($ip, '/api/system/fppd/restart', 10);
    }
    $dropped = ($r->errno != 0);
    if ($dropped) {
        $out("\nLost the connection to $ip before it finished ({$r->error}).  It may still be working.\n");
    }

    $out("Waiting for fppd to come back up:\n");
    yield new RemoteJobSleep(2);
    $endTime = time() + 60;
    $count = 0;
    while (time() < $endTime) {
        $out('.');
        // Not after a dropped connection: the remote may still be building.
        if (++$count == 15 && !$dropped) {
            yield from RemoteJobAction($ip, '/api/system/fppd/restart');
            $count = 1;
        }
        $status = new RemoteJobHttp(RemoteJobURL($ip, '/api/fppd/status'));
        $status->timeout = 10;
        $status->stream = false;
        $status = yield $status;
        if ($status->errno == 0 && $status->httpCode >= 200 && $status->httpCode < 400) {
            $out("\nFPPD Restarted\n");
            // An FPP that doesn't report a failed git fetch stays on its old branch.
            $now = $ok ? yield from RemoteJobSystemInfo($ip, 'Branch') : $branch;
            if ($now !== $branch) {
                $out("FAILED on $ip: " . ($now === ''
                    ? "could not check which branch it is on.  Open its web page to check.\n"
                    : "it is still on branch $now, not $branch.  "
                        . ($dropped ? "It may still be switching.  Check it again in a few minutes.\n" : "See the messages above, then try again.\n")));
                $ok = false;
            }
            return $ok;
        }
        yield new RemoteJobSleep(1);
    }
    $out($dropped
        ? "\nFAILED on $ip: FPP has not started again yet.  It may still be switching.  Check it again in a few minutes.\n"
        : "\nFAILED on $ip: FPP did not start within 60 seconds.  It may still be starting.  Check it in a few minutes.\n");
    return false;
}

/** Job type => generator function(array $job, callable $out). */
function RemoteJobTypes()
{
    return array(
        'upgrade' => 'RemoteJobUpgrade',
        'upgradeOS' => 'RemoteJobUpgradeOS',
        'copyFiles' => 'RemoteJobCopyFiles',
        'pushFiles' => 'RemoteJobPushFiles',
        'changeBranch' => 'RemoteJobChangeBranch',
    );
}
