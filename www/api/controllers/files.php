<?

require_once __DIR__ . '/../../common/audioNormalize.inc.php';

/**
 * Maps a filename to its media directory based on file extension.
 * Falls back to plugin-registered extension mappings in `pluginInfo.json` if no built-in match is found.
 *
 * @param string $filename Filename to inspect.
 * @return string Absolute directory path, or empty string if no match found.
 */
function MapExtention($filename)
{
    global $mediaDirectory, $settings;

    if (preg_match("/\.(fseq|fseq.gz)$/i", $filename)) {
        return GetDirSetting("sequence");
    } else if (preg_match("/\.(p3|ogg|m4a|wav|au|m4p|wma|flac)$/i", $filename)) {
        return GetDirSetting("music");
    } else if (preg_match("/\.(mp4|mkv|avi|mov|mpg|mpeg)$/i", $filename)) {
        return GetDirSetting("video");
    } else if (preg_match("/\.(gif|jpg|jpeg|png)$/i", $filename)) {
        return GetDirSetting("images");
    } else if (preg_match("/\.(eseq)$/i", $filename)) {
        return GetDirSetting("effects");
    } else if (preg_match("/\.(sh|pl|pm|php|py)$/i", $filename)) {
        return GetDirSetting("scripts");
    } else {
        $pluginDirectory = GetDirSetting("plugins");
        if (file_exists($pluginDirectory)) {
            foreach (scandir($pluginDirectory) as $plugin) {
                if (!in_array($plugin, array('.', '..'))) {
                    $pluginInfoFile = $pluginDirectory . "/" . $plugin . "/pluginInfo.json";
                    if (file_exists($pluginInfoFile)) {
                        $pluginConfig = json_decode(file_get_contents($pluginInfoFile), true);
                        if (isset($pluginConfig["fileExtensions"])) {
                            foreach ($pluginConfig["fileExtensions"] as $key => $value) {
                                if (str_ends_with($filename, $key) && isset($value["folder"])) {
                                    return $mediaDirectory . "/" . $value["folder"];
                                }
                            }
                        }
                    }
                }
            }
        }
        return "";
    }
}

/**
 * Resolves a directory key name to its absolute path using settings, then
 * falls back to extension-based mapping.
 *
 * @param string $dirName Logical directory name (e.g. "music", "sequences").
 * @return string Absolute directory path, or empty string if not found.
 */
function MapDirectoryKey($dirName)
{
    // Not a media directory: anything written there runs as a plugin (plugin.php
    // includes it), and installed plugins keep their git config there.  Plugin
    // files are managed by the plugin install/upgrade paths, not the file API.
    if (strtolower($dirName) === 'plugins') {
        return "";
    }
    $dir = GetDirSetting($dirName);
    if ($dir == "") {
        $dir = MapExtention($dirName);
    }
    return $dir;
}

/**
 * Validate that a requested file path stays within its base directory.
 * Returns the contained absolute path on success, otherwise sends 403 and exits.
 */
function FilesValidatePathOrFail($baseDir, $requested, $allowMissingParent = false)
{
    if ($requested === '' || strpos($requested, "\\") !== false || strpos($requested, "\0") !== false) { http_response_code(400); echo json_encode(["status"=>"Invalid path"]); exit; }
    $decoded = rawurldecode($requested);
    if (strpos($requested, '..') !== false || strpos($decoded, '..') !== false || (isset($decoded[0]) && $decoded[0] === '/') || preg_match('/%2e/i', $requested)) { http_response_code(403); echo json_encode(["status"=>"Invalid path"]); exit; }
    // realpath("") is the working directory -- php-fpm's is this script's --
    // so an unmapped directory key would make that the base
    if (!is_string($baseDir) || $baseDir === '') { http_response_code(400); echo json_encode(["status"=>"Invalid Directory"]); exit; }
    $baseReal = realpath($baseDir);
    if ($baseReal === false) { http_response_code(500); exit; }
    $candidate = $baseReal . '/' . $requested;
    $parent = dirname($candidate);
    $realParent = realpath($parent);
    if ($realParent === false) {
        if (!$allowMissingParent) { http_response_code(403); echo json_encode(["status"=>"Invalid path: outside allowed directory"]); exit; }
        $parts = explode('/', $requested);
        array_pop($parts);
        $cur = $baseReal;
        foreach ($parts as $p) { if ($p === '' || $p === '.') continue; if (strpos($p, '..') !== false) { http_response_code(403); exit; } $cur .= '/' . $p; $rp = realpath($cur); if ($rp !== false && !PathIsWithin($rp, $baseReal)) { http_response_code(403); exit; } }
        $realParent = $baseReal;
    }
    if (!PathIsWithin($realParent, $baseReal)) { http_response_code(403); echo json_encode(["status"=>"Invalid path: directory traversal"]); exit; }
    $realLeaf = realpath($candidate);
    if ($realLeaf !== false && !PathIsWithin($realLeaf, $baseReal)) { http_response_code(403); exit; }
    // .htpasswd and the saved interfaces (WiFi keys) belong to their own
    // routes, which never return the secret; see ConfigPathIsCredential().
    if (ConfigPathIsCredential($candidate)) { http_response_code(403); echo json_encode(["status"=>"Invalid path"]); exit; }
    return $candidate;
}

/**
 * Copy file
 *
 * Copies the specified file from `:source` to `:dest` within the given directory.
 *
 * @route POST /api/file/{DirName}/copy/{source}/{dest}
 * @response 200 File copied successfully
 * ```json
 * {
 *   "status": "success",
 *   "original": "test.py",
 *   "new": "test2.py"
 * }
 * ```
 * @response 409 A file named `:dest` already exists; nothing was changed
 * ```json
 * {"status": "File exists", "original": "test.py", "new": "test2.py"}
 * ```
 */
function files_copy()
{
    $filename = params("source");
    $newfilename = params("dest");
    $dir = params("DirName");

    $dir = MapDirectoryKey($dir);

    if ($dir == "") {
        return json(array("status" => "Invalid Directory"));
    }
    if (strpos($filename, '..') !== false || strpos($filename, '/') !== false || strpos($filename, '\\') !== false ||
        strpos($newfilename, '..') !== false || strpos($newfilename, '/') !== false || strpos($newfilename, '\\') !== false) {
        return json(array("status" => "Invalid filename"));
    }
    $srcPath = FilesValidatePathOrFail($dir, $filename);
    $dstPath = FilesValidatePathOrFail($dir, $newfilename, true);

    if (file_exists($dstPath)) {
        http_response_code(409);
        return json(array("status" => "File exists", "original" => $filename, "new" => $newfilename));
    }

    $result = array();

    if (copy($srcPath, $dstPath)) {
        $result['status'] = 'success';
        AN_FileMoved($srcPath, $dstPath, true);
    } else {
        $result['status'] = 'failure';
    }

    $result['original'] = $filename;
    $result['new'] = $newfilename;

    return json($result);
}

/**
 * Rename file
 *
 * Renames the specified file from `:source` to `:dest` within the given directory.
 *
 * @route POST /api/file/{DirName}/rename/{source}/{dest}
 * @response 200 File renamed successfully
 * ```json
 * {
 *   "status": "success",
 *   "original": "test.py",
 *   "new": "test2.py"
 * }
 * ```
 * @response 409 A file named `:dest` already exists; nothing was changed
 * ```json
 * {"status": "File exists", "original": "test.py", "new": "test2.py"}
 * ```
 */
function files_rename()
{
    $filename = params("source");
    $newfilename = params("dest");
    $dir = params("DirName");
    $dir = MapDirectoryKey($dir);

    if ($dir == "") {
        return json(array("status" => "Invalid Directory"));
    }
    if (strpos($filename, '..') !== false || strpos($filename, '/') !== false || strpos($filename, '\\') !== false ||
        strpos($newfilename, '..') !== false || strpos($newfilename, '/') !== false || strpos($newfilename, '\\') !== false) {
        return json(array("status" => "Invalid filename"));
    }
    $srcPath = FilesValidatePathOrFail($dir, $filename);
    $dstPath = FilesValidatePathOrFail($dir, $newfilename, true);

    // Allowed only when it is the source itself: a change of case on a
    // case-folding drive (FAT/exFAT, macOS).
    if (file_exists($dstPath) && @fileinode($dstPath) !== @fileinode($srcPath)) {
        http_response_code(409);
        return json(array("status" => "File exists", "original" => $filename, "new" => $newfilename));
    }

    $result = array();

    if (rename($srcPath, $dstPath)) {
        $result['status'] = 'success';
        AN_FileMoved($srcPath, $dstPath);
    } else {
        $result['status'] = 'failure';
    }

    $result['original'] = $filename;
    $result['new'] = $newfilename;

    return json($result);
}

/**
 * Builds the file listing for a directory. Supports `?nameOnly=1` for a flat
 * name array, otherwise returns an array of file detail objects. For `music`
 * and `video` directories, playtime is appended from the duration cache (null
 * when not yet cached; the client fetches it lazily).
 *
 * @param string $dirName Absolute path to the directory to scan.
 * @param string $prefix  Optional prefix to prepend to each returned filename.
 * @return array Array of filename strings (nameOnly mode) or file detail arrays.
 */
function GetFilesHelper($dirName, $prefix = '')
{
    global $SUDO;

    if ($prefix != '') {
        $prefix .= '/';
    }

    $doSudo = $SUDO;
    $user = get_current_user();
    if ($user == "fpp" || $user == "root") {
        //don't need sudo to do the find so skip it to avoid the pam auth logs
        $doSudo = "";
    }

    // Optional ?maxdepth=N limits how far down the tree we recurse. Default
    // behavior (no param) is unchanged: a full recursive listing.
    $depthArg = "";
    if (isset($_GET['maxdepth'])) {
        $maxDepth = intval($_GET['maxdepth']);
        if ($maxDepth > 0) {
            $depthArg = " -maxdepth $maxDepth";
        }
    }

    // if ?nameOnly=1 was passed, then just array of names
    if (isset($_GET['nameOnly']) && ($_GET['nameOnly'] == '1')) {
        $rc = array();
        $filelist = array();
        exec($doSudo . " find " . escapeshellarg($dirName) . $depthArg . " -type f -follow -printf \"%P\n\"", $filelist);
        foreach ($filelist as $fileName) {
            if ($fileName != '.' && $fileName != '..') {
                if (!preg_match("//u", $fileName)) {
                    $fileName = iconv("ISO-8859-1", 'UTF-8//TRANSLIT', $fileName);
                }
                array_push($rc, $prefix . $fileName);
            }
        }

        if (strtolower(params("DirName")) == "logs") {
            // glob() rather than the bare filename so logrotate's rotated
            // copies (syslog.1, syslog.2.gz, ...) show up too, not just the
            // live file.
            foreach (array_merge(glob("/var/log/messages*"), glob("/var/log/syslog*")) as $f) {
                array_push($rc, $f);
            }
        }
        sort($rc);
        return $rc;
    } else {
        $files = array();
        $subDirList = array();
        exec($doSudo . " find " . escapeshellarg($dirName) . $depthArg . " -type d -follow -printf \"%P|||%T@\n\" | sort", $subDirList);
        foreach ($subDirList as $dirDetails) {
            $Details = explode("|||", $dirDetails);
            $fileName = $Details[0];
            $mTime = $Details[1];
            if ($fileName != "") {
                $current = array();
                $current["name"] = $prefix . $fileName;
                $current["mtime"] = date('m/d/y  h:i A', $mTime);
                $current["sizeBytes"] = 0;
                $current["sizeHuman"] = 'Directory';
                $current["isDirectory"] = true;

                $entries = array($current);

                $files = array_merge($files, $entries);
            }
        }

        $filelist = array();
        exec($doSudo . " find " . escapeshellarg($dirName) . $depthArg . " -type f -follow -printf \"%P|||%s|||%T@\n\" | sort", $filelist);

        $isMedia = strpos(strtolower($dirName), "music") !== false || strpos(strtolower($dirName), "video") !== false;
        // Once for all files, see read_media_cache()
        $durations = $isMedia ? read_media_cache("media_durations.cache") : array();

        foreach ($filelist as $fileDetails) {
            $Details = explode("|||", $fileDetails);
            $fileName = $Details[0];
            $mTime = $Details[2];
            $Size = $Details[1];
            if (!preg_match("//u", $fileName)) {
                $fileName = iconv("ISO-8859-1", 'UTF-8//TRANSLIT', $fileName);
            }
            $current = array();
            $current["name"] = $prefix . $fileName;
            $current["mtime"] = date('m/d/y  h:i A', $mTime);
            // a number whenever it fits; intval() saturates past 2GB on
            // 32-bit PHP, and only those sizes stay strings
            $sizeInt = intval($Size);
            if ($sizeInt < PHP_INT_MAX) {
                $current["sizeBytes"] = $sizeInt;
            } else {
                $current["sizeBytes"] = $Size;
            }
            $current["sizeHuman"] = humanFileSize($Size);

            if ($isMedia) {

                // Cache only -- never probe here.  A cold cache after a bulk
                // upload used to run ffprobe serially for every file before
                // returning anything, so the Audio tab sat blank for minutes.
                // A null playtime tells the file manager to fetch it lazily
                // via /api/media/:name/duration, which populates the cache.
                $cache_duration = media_cache_value($durations, $fileName, $Size, 'duration');
                if ($cache_duration === null && strpos($fileName, '/') !== false) {
                    // Files in subdirectories can't be reached through
                    // /media/:MediaName/duration (the route doesn't take
                    // slashes), so probe those inline as before.  Subdirs
                    // aren't a supported layout, so this stays rare.
                    $resp = GetMetaDataFromFFProbe($fileName);
                    if (isset($resp['format']['duration'])) {
                        $cache_duration = $resp['format']['duration'];
                        media_duration_cache($fileName, $cache_duration, $Size);
                    }
                }
                if ($cache_duration !== null) {
                    $current["playtimeSeconds"] = human_playtime($cache_duration);
                } else {
                    $current["playtimeSeconds"] = null;
                }

            }

            // array_merge() would copy the whole list for every file
            $files[] = $current;

        }

        if (strtolower(params("DirName")) == "logs") {
            // glob() rather than the bare filename so logrotate's rotated
            // copies (syslog.1, syslog.2.gz, ...) show up too, not just the
            // live file.
            foreach (array_merge(glob("/var/log/messages*"), glob("/var/log/syslog*")) as $f) {
                GetFileInfo($files, "", $f);
            }
        }

        return $files;
    }
}

/**
 * Get all files
 *
 * Returns a list of files in the specified media directory.
 *
 * @route GET /api/files/{DirName}
 * @param bool nameOnly When `1`, return a flat array of filenames instead of the default object envelope
 * @param int maxdepth Limit recursion depth (default: unlimited)
 *
 * For `music` and `video`, `playtimeSeconds` is the human-readable duration
 * from the duration cache, or `null` when the file has not been probed yet;
 * `GET /api/media/{MediaName}/duration` probes it and fills the cache.
 * @response 200 Listing of files
 * ```json
 * {
 *   "status": "ok",
 *   "files": [
 *     {
 *       "name": "Christmas Every Day.mp3",
 *       "mtime": "09/23/20  07:47 PM",
 *       "sizeBytes": 7929000,
 *       "sizeHuman": "7.56MB",
 *       "playtimeSeconds": "03m:46s"
 *     }
 *   ]
 * }
 * ```
 * Subdirectories are listed with `"isDirectory": true`, `sizeBytes` 0 and
 * `sizeHuman` "Directory".
 */
function GetFiles()
{
    $dirName = params("DirName");
    check($dirName, "dirName", __FUNCTION__);
    $dirName = MapDirectoryKey($dirName);
    if ($dirName == "") {
        return json(array("status" => "Invalid Directory"));
    }

    // Credential files in the config directory are not served
    // (ConfigPathIsCredential()), so not listed.
    $files = array_values(array_filter(GetFilesHelper($dirName), function ($f) use ($dirName) {
        $name = is_array($f) ? $f['name'] : $f;
        return !ConfigPathIsCredential($dirName . '/' . $name);
    }));
    if (isset($_GET['nameOnly']) && ($_GET['nameOnly'] == '1')) {
        return json($files);
    } else {
        return json(array("status" => "ok", "files" => $files));
    }
}

/**
 * Get sequence frame rates (fps)
 *
 * Returns a map of sequence filename => fps for every `.fseq` file in the
 * sequence directory. This is intentionally split out from the main file
 * listing so the file manager can render the sequence list immediately and
 * lazily fill in the FPS column via this endpoint.
 *
 * The fps is derived from the fseq header StepTime (fps = round(1000 /
 * StepTime)) and cached per file (keyed on name + size) so fsequtils is only
 * run on cache misses.
 *
 * @route GET /api/files/Sequences/fps
 * @response 200 Map of sequence filename to fps
 * ```json
 * {
 *   "GreatestShow.fseq": 40,
 *   "subdir/Intro.fseq": 20
 * }
 * ```
 */
function GetSequenceFPS()
{
    global $fppDir, $SUDO;

    $dir = GetDirSetting("sequences");
    $result = array();

    $doSudo = $SUDO;
    $user = get_current_user();
    if ($user == "fpp" || $user == "root") {
        $doSudo = "";
    }

    $filelist = array();
    exec("$doSudo find " . escapeshellarg($dir) . " -type f -follow -iname '*.fseq' -printf \"%P|||%s\n\"", $filelist);

    // Once for all files, see read_media_cache()
    $known = read_media_cache("sequence_fps.cache");

    foreach ($filelist as $line) {
        $parts = explode("|||", $line);
        $name = $parts[0];
        $size = isset($parts[1]) ? $parts[1] : 0;
        if ($name == "") {
            continue;
        }

        $fps = media_cache_value($known, $name, $size, 'fps');
        if ($fps === null) {
            $full = $dir . "/" . $name;
            $out = array();
            exec($fppDir . "/src/fsequtils -j " . escapeshellarg($full) . " 2> /dev/null", $out);
            if (isset($out[0])) {
                $js = json_decode($out[0], true);
                if (isset($js['StepTime']) && $js['StepTime'] > 0) {
                    $fps = round(1000 / $js['StepTime']);
                    sequence_fps_cache($name, $fps, $size);
                }
            }
        }

        if ($fps !== null) {
            $result[$name] = $fps;
        }
    }

    return json($result);
}

/**
 * Get plugin file info
 *
 * Returns plugin-specific file info for the specified file path. The plugin
 * name, extension category, and file path are read from route parameters.
 * The metadata command is defined in the plugin's `pluginInfo.json`.
 *
 * @route GET /api/file/info/{plugin}/{ext}/**
 * @response 200 Plugin-specific file information
 * ```json
 * {}
 * ```
 */
function GetPluginFileInfo()
{
    global $mediaDirectory;

    $pluginName = params("plugin");
    $ext = params("ext");
    $fileName = params(0);

    // pluginInfo.json's infoCommand runs below; "." would make the plugins
    // directory itself the plugin.
    if (!IsValidPluginName($pluginName)) {
        http_response_code(404);
        return json(array("status" => "Invalid plugin"));
    }

    $pluginDirectory = GetDirSetting("plugins") . "/" . $pluginName;
    if (is_dir($pluginDirectory)) {
        $pluginInfoFile = $pluginDirectory . "/pluginInfo.json";
        if (file_exists($pluginInfoFile)) {
            $pluginConfig = json_decode(file_get_contents($pluginInfoFile), true);
            if (
                isset($pluginConfig["fileExtensions"])
                && isset($pluginConfig["fileExtensions"][$ext])
                && isset($pluginConfig["fileExtensions"][$ext]["infoCommand"])
            ) {
                $cmd = $pluginDirectory . "/" . $pluginConfig["fileExtensions"][$ext]["infoCommand"];
                $cmd .= " ";

                if (isset($pluginConfig["fileExtensions"][$ext]["folder"])) {
                    $fileName = $mediaDirectory . "/" . $pluginConfig["fileExtensions"][$ext]["folder"] . "/" . $fileName;
                }
                $cmd .= escapeshellarg($fileName);
                send_header('Content-Type: application/json; charset=' . strtolower(option('encoding')));
                return shell_exec($cmd);
            }
        }
    }
    return json(array("status" => "ERROR: Could not find information for file $fileName"));
}

/**
 * Notifies the first matching plugin that a file has been uploaded by running
 * that plugin's registered `onUpload` handler command.
 *
 * @param string $dir      Absolute directory path where the file was placed.
 * @param string $filename Filename that was uploaded.
 * @return string Output from the plugin handler, or an error string if no handler found.
 */
function CallPluginFileUploaded($dir, $filename)
{
    $pluginDirectory = GetDirSetting("plugins");
    if (file_exists($pluginDirectory)) {
        foreach (scandir($pluginDirectory) as $plugin) {
            if ($plugin == "." || $plugin == "..") {
                continue;
            }
            $pluginInfoFile = $pluginDirectory . "/" . $plugin . "/pluginInfo.json";
            if (file_exists($pluginInfoFile)) {
                $pluginConfig = json_decode(file_get_contents($pluginInfoFile), true);
                if (isset($pluginConfig["fileExtensions"])) {
                    foreach ($pluginConfig["fileExtensions"] as $key => $value) {
                        if (str_ends_with($filename, $key) && isset($value["onUpload"])) {
                            $cmd = $pluginDirectory . "/" . $plugin . "/" . $pluginConfig["fileExtensions"][$key]["onUpload"];
                            $cmd .= " ";
                            $cmd .= escapeshellarg($dir . "/" . $filename);
                            $ret = shell_exec($cmd);
                            clearstatcache();
                            return $ret;
                        }
                    }
                }
            }
        }
    }
    return "Could not find plugin to handle " . $filename;
}

/**
 * Notify plugin of upload
 *
 * Notifies any plugin that has registered an `onUpload` handler for the given
 * file extension. `:ext` is the extension category and `**` is the file path.
 *
 * @route GET /api/file/onUpload/{ext}/**
 * @response 200 Plugin notified of upload
 * ```json
 * {"status": "OK"}
 * ```
 */
function PluginFileOnUpload()
{
    global $mediaDirectory;

    $ext = params("ext");
    $fileName = params(0);
    return CallPluginFileUploaded($mediaDirectory . "/" . $ext, $fileName);
}

/**
 * Moves a newly uploaded file from the upload staging directory to the correct
 * media subdirectory as registered by a plugin's `pluginInfo.json`, then fires
 * the plugin's `onUpload` handler.
 *
 * @param string $uploadDir Absolute path to the staging upload directory.
 * @param string $filename  Filename to move.
 * @return bool True on success, false if the rename failed.
 */
function MovePluginFile($uploadDir, $filename)
{
    global $mediaDirectory;
    $pluginDirectory = GetDirSetting("plugins");
    if (file_exists($pluginDirectory)) {
        foreach (scandir($pluginDirectory) as $plugin) {
            if (!in_array($plugin, array('.', '..'))) {
                $pluginInfoFile = $pluginDirectory . "/" . $plugin . "/pluginInfo.json";
                if (file_exists($pluginInfoFile)) {
                    $pluginConfig = json_decode(file_get_contents($pluginInfoFile), true);
                    if (isset($pluginConfig["fileExtensions"])) {
                        foreach ($pluginConfig["fileExtensions"] as $key => $value) {
                            if (str_ends_with($filename, $key) && isset($value["folder"])) {
                                // $value["folder"] comes from the plugin's own
                                // pluginInfo.json: refuse anything that would
                                // resolve outside the media directory (absolute
                                // paths, "..", NUL, backslashes). The media dir
                                // itself is the only value that may resolve to
                                // the base; anything else must stay beneath it.
                                // A folder that fails validation (or whose
                                // directory does not exist) fails the move, the
                                // same outcome rename() produces today.
                                $folder = $value["folder"];
                                if (!is_string($folder) || $folder === '' || $folder[0] === '/' || strpos($folder, "\0") !== false || strpos($folder, "\\") !== false) {
                                    return false;
                                }
                                $fparts = explode('/', $folder);
                                $folderOk = true;
                                foreach ($fparts as $fp) {
                                    if ($fp === '' || $fp === '.') {
                                        continue;
                                    }
                                    if ($fp === '..') {
                                        $folderOk = false;
                                        break;
                                    }
                                }
                                $realMedia = realpath($mediaDirectory);
                                $realDest = $folderOk ? realpath($mediaDirectory . "/" . $folder) : false;
                                if (!$folderOk || $realMedia === false || $realDest === false || ($realDest !== $realMedia && strpos($realDest, rtrim($realMedia, '/') . '/') !== 0)) {
                                    return false;
                                }
                                if (!rename($uploadDir . "/" . $filename, $mediaDirectory . "/" . $value["folder"] . "/" . $filename)) {
                                    return false;
                                }
                                CallPluginFileUploaded($mediaDirectory . "/" . $value["folder"], $filename);
                            }
                        }
                    }
                }
            }
        }
    }
    return true;
}

/**
 * Get file contents
 *
 * Downloads the specified file from a media directory.
 *
 * Crash and Diagnostic Reports (`DirName` `Crashes`) are for the user to
 * download through FPP's UI (File Manager > Crash Reports); scripts and other API
 * clients must not fetch them. The server cannot tell callers apart, so this
 * is a rule for clients, not something it enforces.
 *
 * @route GET /api/file/{DirName}/**
 * @param int tail Return the last N lines instead of the whole file
 * @param bool play When `1`, set a playback-oriented content type instead of a forced attachment
 * @param bool attach When `1`, force attachment download for images
 * @response 200 File contents; content type varies by file extension and query params
 * ```bytes
 * [Content-Type: application/octet-stream]
 * ```
 * @response 404 File not found
 * ```text
 * File <path> does not exist.
 * ```
 */
function GetFile()
{
    $dirName = params("DirName");
    $fileName = params(0);
    $lines = -1;
    $play = 0;
    $attach = 0;

    if (isset($_GET['tail'])) {
        $lines = intval($_GET['tail']);
    }

    if (isset($_GET['play'])) {
        $play = intval($_GET['play']);
    }

    if (isset($_GET['attach'])) {
        $attach = intval($_GET['attach']);
    }

    GetFileImpl($dirName, $fileName, $lines, $play, $attach);
}

/**
 * Core implementation for file download. Resolves the logical directory name,
 * sets appropriate `Content-Type` and `Content-Disposition` headers based on mode,
 * and streams the file (or its tail) to the response.
 *
 * @param string $dir      Logical directory name (e.g. "Images", "Logs").
 * @param string $filename Relative filename within the directory.
 * @param int    $lines    Number of tail lines to return; -1 for the full file.
 * @param int    $play     1 to set a playback content type instead of download.
 * @param int    $attach   1 to force attachment Content-Disposition for images.
 * @return void
 */
function GetFileImpl($dir, $filename, $lines, $play, $attach)
{
    global $SUDO;
    $isImage = 0;
    $isLog = 0;
    if ($dir == 'Images') {
        $isImage = 1;
    } else if ($dir == "Logs") {
        $isLog = 1;
    }

    $dir = MapDirectoryKey($dir);

    if ($dir == "") {
        return;
    }

    if ($isLog == 1 && (substr($filename, 0, 8) == "var/log/")) {
        $dir = "/var/log";
        $filename = substr($filename, 8);
    }

    $fullPath = FilesValidatePathOrFail($dir, $filename);
    if (!file_exists($fullPath) || !is_file($fullPath)) {
        http_response_code(404);
        header('Content-type: text/plain');
        echo "File $fullPath does not exist.";
        return;
    }

    // These are the user's files, served from this player's origin: an
    // upload, a MultiSync push or a sequence package can put anything in
    // them.  Never let one run as a page here.  The type comes from the
    // extension, never from sniffing the content (an "x.png" holding HTML
    // came back as text/html), anything else is plain bytes, and the
    // sandbox stops script even in an SVG opened directly.  An <img>,
    // <audio> or <video> loading the file is unaffected.
    header('X-Content-Type-Options: nosniff');
    header('Content-Security-Policy: sandbox');

    if ($play) {
        // Standard types, so every browser's <audio>/<video> accepts them
        // (was audio/mp3, video/mov, video/mkv, video/avi, and a second
        // "mpg" test that made video/mpeg unreachable).
        static $playTypes = array(
            'mp3' => 'audio/mpeg', 'ogg' => 'audio/ogg', 'oga' => 'audio/ogg', 'opus' => 'audio/ogg',
            'flac' => 'audio/flac', 'm4a' => 'audio/mp4', 'm4p' => 'audio/mp4', 'aac' => 'audio/aac', 'wav' => 'audio/wav',
            'mp4' => 'video/mp4', 'm4v' => 'video/mp4', 'mov' => 'video/quicktime', 'webm' => 'video/webm',
            'mkv' => 'video/x-matroska', 'avi' => 'video/x-msvideo', 'mpg' => 'video/mpeg', 'mpeg' => 'video/mpeg');
        $ext = strtolower(pathinfo($filename, PATHINFO_EXTENSION));
        header('Content-type: ' . ($playTypes[$ext] ?? 'application/octet-stream'));

    } else if ($isImage) {
        static $imageTypes = array(
            'png' => 'image/png', 'jpg' => 'image/jpeg', 'jpeg' => 'image/jpeg',
            'gif' => 'image/gif', 'webp' => 'image/webp', 'bmp' => 'image/bmp',
            'ico' => 'image/x-icon', 'svg' => 'image/svg+xml', 'avif' => 'image/avif');
        $ext = strtolower(pathinfo($filename, PATHINFO_EXTENSION));
        header('Content-type: ' . ($imageTypes[$ext] ?? 'application/octet-stream'));

        if ($attach == 1) {
            header('Content-disposition: attachment;filename="' . SanitizeDownloadFilename($filename) . '"');
        }

    } else {
        header('Content-type: application/binary');
        header('Content-disposition: attachment;filename="' . SanitizeDownloadFilename($filename) . '"');
    }

    if (ob_get_level()) {
        ob_end_clean();
    }
    //Each branch below flushes the headers only once it has set the last of
    //them (an error status included): after flush() has sent them, header()
    //and http_response_code() change nothing.  No Content-Length: Apache
    //2.4.59 and later (mod_proxy_fcgi, the CVE-2024-24795 fix) drops the one
    //a FastCGI reply sets, so a download goes out chunked whatever PHP says.
    //Playback (ServeFileRange) is the exception: apache2.site lets its
    //Content-Length through, which a 206 needs.
    if ($lines == -1) {
        //A configuration backup keeps its large, unchanged areas in a shared blob
        //store instead of a copy per backup (see InlineBackupBlobs).  Anything
        //leaving the box has to be whole or the recipient gets a file referring to
        //blobs they do not have, so rebuild it on the way out exactly as the
        //Backups page does for its own download button.  The file manager reaches
        //these through the Config tab, which lists config/backups recursively.
        $backupDir = @realpath(GetDirSetting('JsonBackups'));
        $filePath = @realpath($fullPath);

        if ($backupDir !== false && $filePath !== false &&
            strpos($filePath, $backupDir . '/') === 0 &&
            str_ends_with(strtolower($filePath), '.json')) {
            $raw = file_get_contents($filePath);

            if ($raw !== false && strpos($raw, '"__fppBlob"') !== false) {
                $blobError = '';
                $whole = InlineBackupBlobs($raw, GetBackupBlobDir($backupDir), $blobError);

                if ($whole === false) {
                    //Handing over the raw file would give them a backup that cannot
                    //be restored, and no indication of why until they tried
                    error_log("GetFileImpl: cannot rebuild backup '$filePath' - $blobError");
                    http_response_code(500);
                    header('Content-type: text/plain');
                    echo "Unable to rebuild backup $filename: $blobError";
                    exit;
                }

                echo $whole;
                exit;
            }
        }

        if ($play && ServeFileRange($fullPath)) {
            exit;
        }
        flush();
        passthru($SUDO . " cat " . escapeshellarg($fullPath));
    } else {
        flush();
        passthru($SUDO . ' tail -' . $lines . ' ' . escapeshellarg($fullPath));
    }
    exit;
}

/**
 * Serve a media file for playback with HTTP range support (RFC 9110 single
 * ranges): "Accept-Ranges: bytes", 206 Partial Content for "Range: bytes=a-b",
 * "a-" and "-n", 416 for a range past the end.  Browsers' <audio>/<video>
 * request ranges to start playing straight away and to seek; without them they
 * may wait for the whole file, which over Wi-Fi to a Pi took minutes.
 *
 * The response carries the file's ETag and Last-Modified, and an If-Range that
 * matches neither gets the whole file instead of the range.  A song replaced
 * while it plays (a re-upload, a MultiSync push) then can't have bytes of the
 * new file spliced onto the player's copy of the old one.
 *
 * Returns false, sending nothing, when the file can't be read directly or is
 * too big for this PHP's file offsets (32-bit images, over 2 GB); the caller
 * then falls back to sending the whole file as before.
 *
 * @param string $fullPath Absolute, already validated path.
 * @return bool True when the response was sent.
 */
function ServeFileRange($fullPath)
{
    $size = real_filesize($fullPath);
    if (!is_int($size) || $size < 0 || (PHP_INT_SIZE === 4 && $size > 0x7FFFFFFF)) {
        return false;
    }
    $fh = @fopen($fullPath, 'rb');
    if ($fh === false) {
        return false;
    }

    header('Accept-Ranges: bytes');
    if (fppSendFileCacheValidators($fullPath)) {
        fclose($fh);
        return true;
    }

    $range = $_SERVER['HTTP_RANGE'] ?? '';
    $ifRange = trim($_SERVER['HTTP_IF_RANGE'] ?? '');
    if ($range !== '' && $ifRange !== '') {
        // Exact match against the validators just sent: an ETag, or a date
        // equal to Last-Modified.  A file with neither (one rewritten within
        // the last second) never matches, which is the safe answer.
        $validators = array();
        foreach (headers_list() as $h) {
            if (preg_match('/^(ETag|Last-Modified):\s*(.*)$/i', $h, $v)) {
                $validators[] = trim($v[2]);
            }
        }
        if (!in_array($ifRange, $validators, true)) {
            $range = '';
        }
    }

    $start = 0;
    $end = $size - 1;
    $partial = false;
    // Only a single range is honoured; anything else, including one whose
    // last byte comes before its first, is not a valid range and gets the
    // whole file, as the RFC asks.
    if ($size > 0 && preg_match('/^bytes=(\d*)-(\d*)$/', trim($range), $m) && ($m[1] !== '' || $m[2] !== '') &&
        ($m[1] === '' || $m[2] === '' || intval($m[2]) >= intval($m[1]))) {
        if ($m[1] === '') {
            // Suffix: the last n bytes.
            $start = max(0, $size - intval($m[2]));
        } else {
            $start = intval($m[1]);
            if ($m[2] !== '') {
                $end = min(intval($m[2]), $size - 1);
            }
        }
        // Past the end, or a zero-length suffix ("-0").
        if ($start >= $size || $start > $end) {
            fclose($fh);
            http_response_code(416);
            header('Content-Range: bytes */' . $size);
            header('Content-Length: 0');
            return true;
        }
        $partial = true;
    }

    if ($partial) {
        http_response_code(206);
        header('Content-Range: bytes ' . $start . '-' . $end . '/' . $size);
    }
    $length = $size > 0 ? $end - $start + 1 : 0;
    header('Content-Length: ' . $length);
    if (($_SERVER['REQUEST_METHOD'] ?? 'GET') === 'HEAD') {
        fclose($fh);
        return true;
    }

    if ($start > 0) {
        fseek($fh, $start);
    }
    // Media players drop a connection as soon as they have enough; stop
    // reading then instead of pushing the rest of the file into a dead socket.
    while ($length > 0 && !feof($fh) && !connection_aborted()) {
        $chunk = fread($fh, min(65536, $length));
        if ($chunk === false || $chunk === '') {
            break;
        }
        echo $chunk;
        flush();
        $length -= strlen($chunk);
    }
    fclose($fh);
    return true;
}

/**
 * Locates a file within a directory, trying the raw name, URL-decoded name,
 * sanitized name, and ISO-8859-1 to UTF-8 conversion in order.
 *
 * @param string $dir      Absolute directory path to search in.
 * @param string $filename Filename to locate.
 * @return string The resolved filename (possibly transformed), or the original if not found.
 */
function findFile($dir, $filename)
{
    // Only ever a file directly in $dir.  The variants below decode the name
    // again, so a "%2F" or "..%2F" that was a single path segment to the router
    // can turn into a separator here; such a candidate is skipped, and a name
    // that is not a bare filename at all gives false.
    $bare = function ($f) {
        return is_string($f) && $f !== '' && $f !== '.' && $f !== '..' && strpbrk($f, "/\\\0") === false;
    };
    $candidates = array($filename, urldecode($filename));
    $tempFile = sanitizeFilename($filename);
    $candidates[] = $tempFile;
    $candidates[] = urldecode($tempFile);
    if (!preg_match("//u", $filename)) {
        $tempFile = iconv("ISO-8859-1", 'UTF-8//TRANSLIT', $filename);
        $candidates[] = $tempFile;
        $candidates[] = urldecode($tempFile);
    }
    foreach ($candidates as $candidate) {
        if ($bare($candidate) && file_exists($dir . "/" . $candidate)) {
            return $candidate;
        }
    }
    return $bare($filename) ? $filename : false;
}

/**
 * Move file
 *
 * Moves the specified file from the `uploads` directory to the correct media
 * subfolder based on its extension, returning a status of `OK` or an error
 * message if not successful.
 *
 * @route POST /api/file/move/{fileName}
 * @route GET /api/file/move/{fileName} deprecated
 * @response 200 File moved to media directory
 * ```json
 * {"status": "OK"}
 * ```
 */
function MoveFile()
{
    global $mediaDirectory, $uploadDirectory, $musicDirectory, $sequenceDirectory, $videoDirectory, $effectDirectory, $scriptDirectory, $imageDirectory, $configDirectory, $SUDO;

    // Like files_copy()/files_rename() above: the name must be a bare filename.
    // findFile() tries urldecoded/sanitized/transliterated variants, any of
    // which could otherwise resolve outside upload/ (and every destination
    // below is built by concatenation), so gate both the request and result.
    // Quotes stay allowed: Firefox/xLights upload with " intact (see below).
    $requested = params("fileName");
    if (!is_string($requested) || strpos($requested, '..') !== false || strpos($requested, '/') !== false || strpos($requested, '\\') !== false) {
        return json(array("status" => "Invalid filename"));
    }

    $file = findFile($uploadDirectory, $requested);
    if (!is_string($file) || strpos($file, '..') !== false || strpos($file, '/') !== false || strpos($file, '\\') !== false) {
        return json(array("status" => "Invalid filename"));
    }

    // Fix double quote uploading by simply moving the file first, if we find it with URL encoding
    if (strstr($file, '"')) {
        if (!rename($uploadDirectory . "/" . preg_replace('/"/', '%22', $file), $uploadDirectory . "/" . $file)) {
            //Firefox and xLights will upload with " intact so if the rename doesn't work, it's OK
        }
    }

    if (!file_exists($uploadDirectory . "/" . $file)) {
        $tempFile = sanitizeFilename($file);
        if (file_exists($uploadDirectory . "/" . $tempFile)) {
            // was sanitized during upload process
            $file = $tempFile;
        }
    }

    $status = "OK";

    if (file_exists($uploadDirectory . "/" . $file)) {
        if (preg_match("/\.(fseq)$/i", $file)) {
            if (!rename($uploadDirectory . "/" . $file, $sequenceDirectory . '/' . $file)) {
                $status = "ERROR: Couldn't move sequence file";
                return json(array("status" => $status));
            }
            // older than this upload: fppd would swap it in on the next open
            @unlink($sequenceDirectory . '/' . $file . '.replace');
        } else if (preg_match("/\.(fseq.gz)$/i", $file)) {
            if (!rename($uploadDirectory . "/" . $file, $sequenceDirectory . '/' . $file)) {
                $status = "ERROR: Couldn't move sequence file";
                return json(array("status" => $status));
            }
            $nfile = $file;
            exec("$SUDO gunzip -f " . escapeshellarg($sequenceDirectory . "/" . $nfile));
            @unlink($sequenceDirectory . '/' . preg_replace('/\.gz$/i', '', $file) . '.replace');
        } else if (preg_match("/\.(eseq)$/i", $file)) {
            if (!rename($uploadDirectory . "/" . $file, $effectDirectory . '/' . $file)) {
                $status = "ERROR: Couldn't move effect file";
                return json(array("status" => $status));
            }
        } else if (preg_match("/\.(mp4|mkv|avi|mov|mpg|mpeg)$/i", $file)) {
            if (!rename($uploadDirectory . "/" . $file, $videoDirectory . '/' . $file)) {
                $status = "ERROR: Couldn't move video file";
                return json(array("status" => $status));
            }
        } else if (preg_match("/\.(gif|jpg|jpeg|png)$/i", $file)) {
            if (!rename($uploadDirectory . "/" . $file, $imageDirectory . '/' . $file)) {
                $status = "ERROR: Couldn't move image file";
                return json(array("status" => $status));
            }
        } else if (preg_match("/\.(sh|pl|pm|php|py)$/i", $file)) {
            // Get rid of any DOS newlines
            $contents = file_get_contents($uploadDirectory . "/" . $file);
            $contents = str_replace("\r", "", $contents);
            file_put_contents($uploadDirectory . "/" . $file, $contents);

            if (!rename($uploadDirectory . "/" . $file, $scriptDirectory . '/' . $file)) {
                $status = "ERROR: Couldn't move script file";
                return json(array("status" => $status));
            }
        } else if (preg_match("/\.(mp3|ogg|m4a|wav|au|m4p|wma|flac|aac)$/i", $file)) {
            if (!rename($uploadDirectory . "/" . $file, $musicDirectory . '/' . $file)) {
                $status = "ERROR: Couldn't move music file";
                return json(array("status" => $status));
            }
        } else if (preg_match("/eeprom\.bin$/i", $file)) {
            if (!rename($uploadDirectory . "/" . $file, $configDirectory . '/cape-eeprom.bin')) {
                $status = "ERROR: Couldn't move eeprom file";
                return json(array("status" => $status));
            }
        } else {
            if (!MovePluginFile($uploadDirectory, $file)) {
                $status = "ERROR: Couldn't move file";
                return json(array("status" => $status));
            }
        }
    } else {
        $status = "ERROR: Couldn't find file '" . $file . "' in upload directory";
    }
    return json(array("status" => $status));
}

/**
 * Get zip file of directories
 *
 * Downloads all files in the specified directory (or comma-separated list of
 * directories) as a zip archive. `logs` and `config` are handled specially to
 * include system log and config files.
 *
 * Deprecated; will be removed in FPP 11. The FPP UI no longer calls this
 * endpoint, and there is no API replacement that hands the bundle to the
 * caller: build a Diagnostic Report with `POST /api/crashes/report` and have
 * the user download or send it from the FPP UI.
 *
 * @route GET /api/files/zip/{DirNames}
 * @badge "Deprecated — will be removed in FPP 11" warning
 * @response 200 Binary file stream of the compressed system archive.
 * ```bytes
 * [Raw Binary Stream: application/zip]
 * Content-Disposition: attachment; filename="FPP_backup_20230124.zip"
 * Size: Variable (compressed zip archive)
 * ```
 */
function GetZipDir()
{
    global $mediaDirectory;

    $dirNames = params("DirNames");
    $dirNameArray = explode(',', $dirNames);

    if (count($dirNameArray) == 1) {
        $zipName = $dirNames;
    } else {
        $zipName = "all";
    }

    // Re-format the file name
    $filename = tempnam("/tmp", "FPP_$zipName");

    // Create the object
    $zip = new ZipArchive();
    if ($zip->open($filename, ZIPARCHIVE::CREATE) !== true) {
        exit("Cannot open '$filename'\n");
    }

    foreach ($dirNameArray as $dirName) {

        //Logs and Config are special
        if (strtolower($dirName) == "logs") {
            ZipLogs($zip);
        } else if (strtolower($dirName) == "config") {
            ZipConfigs($zip);
        } else {
            $dir = MapDirectoryKey($dirName);
            if (file_exists($dir) && $dir != "") {
                ZipDirectory($zip, $dirName, $dir);
            } else {
                $zip->close();
                return json(array("status" => "Directory not found: Name:$dirName, Path:$dir"));
            }
        }
    }

    $zip->close();

    // "<HostName>_<what>_<date>_<time>.zip" -- the host name identifies the box a
    // support bundle came from, and leads like backup.php's filenames do. It
    // replaces the old "FPP_" prefix rather than joining it, since host names
    // usually start with FPP already. The date/time separator is '_' so the
    // extension is the only '.' in the name.
    //
    // HostName is user-settable and is NOT sanitized on the way in: PutSetting()
    // writes the raw request body to the settings file and only cleans the copy
    // it passes to the hostname command. Reduce it here to the charset FPP's own
    // hostname rules allow before it reaches a response header.
    $hostName = preg_replace('/[^-a-zA-Z0-9]/', '', GetSettingValue('HostName', ''));
    if ($hostName == '') {
        $hostName = 'FPP';
    }
    $timestamp = date('Ymd_Hi');

    header('Content-type: application/zip');
    header('Content-disposition: attachment;filename="' . SanitizeDownloadFilename($hostName . '_' . $zipName . '_' . $timestamp . '.zip') . '"');
    ob_clean();
    flush();
    readfile($filename);
    unlink($filename);
    exit();
}

/**
 * Adds log files and configuration files to the given `ZipArchive`. Includes
 * system logs, FPP config files, ALSA configuration, and `git` status/diff.
 *
 * @param ZipArchive $zip The archive to add files to.
 * @return void
 */
function ZipLogs($zip)
{
    global $SUDO;
    global $settings;
    global $logDirectory;
    global $mediaDirectory;

    ZipConfigs($zip);

    // Logs that are no longer generated at all. fppd.log has replaced them and is
    // written continuously, so it always carries the current picture -- there is
    // no "wait and see" case for these the way there is for the upgrade/plugin
    // logs below. (git_fetch.log is no longer written either: scripts/git_fetch
    // dropped logOutput, since both callers in git.php discard its output and it
    // was excluded from this zip anyway; its one useful line, "github
    // unreachable", is now a breadcrumb in fppd.log.)
    $ignore_files = array(
        "git_branch.log", // -> fpp_system_upgrades.log
        "git_checkout_version.log", // -> fpp_system_upgrades.log
        "git_fetch.log", // no longer written; was noise with no reader
        "fppd_start.log", // -> fppd.log
        "fppd_stop.log", // -> fppd.log
        "fppd_restart.log", // -> fppd.log
        "fpp_init.log", // -> fppd.log (FPPINIT start)
        "fpp_boot.log", // -> fppd.log (FPPINIT postNetwork)
        "start_kiosk.log", // -> fppd.log
        "mp3gain.log", // -> fppd.log
        "fpp_backup_filecopy_last.log", // -> fppd.log (feed is now unlinked, not renamed)
        "troubleshootingCommands.log", // stale copy from older versions -> Diagnostic Report
        "healthCheck.log", // stale copy from older versions -> Diagnostic Report
    );

    // Superseded upgrade/plugin logs are dropped only ONCE their replacement has
    // a run of its own. On a box that upgraded INTO this version, git_pull.log /
    // upgrade_config.log / install_plugin.log still hold the history of that
    // box's last upgrade, while fpp_system_upgrades.log and fpp_plugin_manager.log do
    // not exist yet -- excluding them on sight would throw away the only copy of
    // exactly what support asks for. Once the new file has content it is the
    // better record and the old one is dead weight (git_pull.log alone runs to
    // 4MB of submodule chatter). This makes the file itself decide, so no upgrade
    // step has to migrate anything and no release has to "remember" to flip it.
    $superseded = array(
        "fpp_system_upgrades.log" => array("git_pull.log", "upgrade_config.log"),
        "fpp_plugin_manager.log" => array("install_plugin.log", "uninstall_plugin.log", "upgrade_plugin.log", "plugin.log"),
    );
    foreach ($superseded as $replacement => $oldLogs) {
        $rp = $logDirectory . '/' . $replacement;
        if (file_exists($rp) && filesize($rp) > 0) {
            $ignore_files = array_merge($ignore_files, $oldLogs);
        }
    }

    foreach (scandir($logDirectory) as $file) {
        if ($file == "." || $file == ".." || in_array($file, $ignore_files)) {
            continue;
        }
        $zip->addFile($logDirectory . '/' . $file, "logs/" . $file);
    }

    // glob() rather than the bare filename so logrotate's rotated copies
    // (syslog.1, syslog.2.gz, ...) get bundled too, not just the live file.
    // Only the bare name (no rotation suffix) gets the ".log" rename - it's
    // there so an extensionless file is still recognizable/openable once
    // unzipped; the rotated names already carry their own suffix (.1, .2.gz).
    foreach (array_merge(glob("/var/log/messages*"), glob("/var/log/syslog*")) as $f) {
        if (!is_readable($f)) {
            continue;
        }
        $base = basename($f);
        $zipName = (strpos($base, '.') === false) ? $base . ".log" : $base;
        $zip->addFile($f, "logs/" . $zipName);
    }

    exec("/usr/bin/git --work-tree=" . gitBaseDirectory() . "/ status", $output, $return_val);
    if ($return_val != 0) {
        error_log("Unable to get a git status for logs");
    } else {
        $zip->addFromString("logs/git_status.txt", implode("\n", $output) . "\n");
    }
    unset($output);

    exec("/usr/bin/git --work-tree=" . gitBaseDirectory() . "/ diff", $output, $return_val);
    if ($return_val != 0) {
        error_log("Unable to get a git diff for logs");
    } else {
        $zip->addFromString("logs/fpp_git.diff", implode("\n", $output) . "\n");
    }
    unset($output);
}

/**
 * Adds FPP configuration files (channel outputs, schedules, settings, etc.)
 * to the given `ZipArchive`, scrubbing sensitive values from `JSON` files.
 *
 * @param ZipArchive $zip The archive to add files to.
 * @return void
 */
function ZipConfigs($zip)
{
    global $SUDO;
    global $mediaDirectory;

    $files = array(
        "channelmemorymaps",
        "channeloutputs",
        "channelremap",
        "config/channeloutputs.json",
        //new v2 config files
        "config/channeloutputs.json",
        "config/ci-universes.json",
        "config/ci-dmx.json",
        "config/co-bbbStrings.json",
        "config/co-pwm.json",
        "config/commandPresets.json",
        "config/co-other.json",
        "config/co-pixelStrings.json",
        "config/co-universes.json",
        "config/instantCommand.json",
        "config/model-overlays.json",
        "config/outputprocessors.json",
        "config/schedule.json",
        // Plugin-update verdicts, reasons and the last sweep (tokens already redacted).
        "cache/plugin_updates.json",
        "settings",
        "universes",
        "fpp-info.json",
    );

    foreach ($files as $file) {
        if (file_exists("$mediaDirectory/$file")) {
            $fileData = '';
            //Handle these files differently, as they are CSV or other, and not a ini or JSON file
            //ScrubFile assumes a INI file for files with the .json extension
            if (in_array($file, array('schedule', 'channelmemorymaps', 'channeloutputs', 'channelremap', 'universes'))) {
                $fileData = file_get_contents("$mediaDirectory/$file");
            } else {
                $fileData = ScrubFile("$mediaDirectory/$file");
            }
            $zip->addFromString("$file", $fileData);
        }
    }

    // /root/.asoundrc is only readable by root, should use /etc/ version
    exec($SUDO . " cat /root/.asoundrc", $output, $return_val);
    if ($return_val != 0) {
        error_log("Unable to read /root/.asoundrc");
    } else {
        $zip->addFromString("asoundrc", implode("\n", $output) . "\n");
    }
    unset($output);
}

/**
 * Adds all files in a directory to the given `ZipArchive` under the specified
 * archive name prefix.
 *
 * @param ZipArchive $zip       The archive to add files to.
 * @param string     $name      Archive path prefix for the files.
 * @param string     $directory Absolute path to the directory to add.
 * @return void
 */
function ZipDirectory($zip, $name, $directory)
{
    global $mediaDirectory;
    foreach (scandir($directory) as $file) {
        if ($file == "." || $file == "..") {
            continue;
        }
        $zip->addFile("$directory/$file", "$name/$file");
    }
}

/**
 * Recursively removes a directory and all of its contents.
 *
 * @param string $dir Absolute path to the directory to remove.
 * @return void
 */
function removeDir(string $dir): void
{
    $it = new RecursiveDirectoryIterator($dir, RecursiveDirectoryIterator::SKIP_DOTS);
    $files = new RecursiveIteratorIterator(
        $it,
        RecursiveIteratorIterator::CHILD_FIRST
    );
    foreach ($files as $file) {
        if ($file->isDir()) {
            rmdir($file->getPathname());
        } else {
            unlink($file->getPathname());
        }
    }
    rmdir($dir);
}

/**
 * Delete file or directory
 *
 * Deletes the specified file or directory from a media directory. Validates
 * the resolved path against the allowed base directory to prevent path traversal.
 *
 * @route DELETE /api/file/{DirName}/**
 * @response 200 File or directory deleted
 * ```json
 * {
 *   "status": "OK",
 *   "file": "block_driveways.xbkp",
 *   "dir": "uploads"
 * }
 * ```
 * @response 403 The path resolves outside the directory
 * @response 404 No such file
 */
function DeleteFile()
{
    global $uploadDirectory;

    $status = "File not found";
    $dirName = params("DirName");
    $dir = MapDirectoryKey($dirName);
    $fileName = params(0);

    if ($dir == "") {
        // An unknown key, or "plugins", maps to "".  realpath("") below is the
        // working directory (www/api under php-fpm), which then passed the
        // containment check as the base: DELETE /api/file/plugins/opt/fpp/www/api/...
        // removed FPP's own files.
        http_response_code(400);
        return json(array("status" => "Invalid Directory", "file" => $fileName, "dir" => $dirName));
    }
    if ($fileName == "" && $dir == $uploadDirectory) {
        // Hitting cancel on an upload will call delete with no filename
        return json(array("status" => "Invalid parameters", "file" => $fileName, "dir" => $dirName));
    }

    // Avoid too much saniziation so that we can delete files with unicode in them
    $allowedDir = realpath($dir); // Allowed base directory
    $constructedPath = "$dir/$fileName";
    $fullPath = realpath($constructedPath); // Full resolved path of the target file

    //The Config tab lists config/backups recursively, which puts the blob store
    //within reach of the delete button.  A blob is shared config rather than a
    //file of its own, so refuse - and say which backups would be lost.  Enforced
    //here rather than as a prompt on the page so it holds for every caller.
    $blobRefusal = ($fullPath !== false) ? DescribeBackupBlobDeletion($fullPath) : '';

    if (!$allowedDir || !$fullPath) {
        // realpath() fails for a name that is not there.
        http_response_code(404);
        $status = "File Not Found";
    } else if (!PathIsWithin($fullPath, $allowedDir)) {
        // Refused, and said so in the status like the GET and POST routes do;
        // it used to come back as a 200.
        http_response_code(403);
        $status = "Invalid path: directory traversal detected or file outside allowed directory";
    } else if ($fullPath === $allowedDir) {
        // An empty name (DELETE /api/file/sequences/) or "." resolved to the
        // directory itself, which removeDir() below emptied and removed.
        $status = "Invalid path: refusing to delete the whole directory";
    } else if (ConfigPathIsCredential($constructedPath)) {
        // .htpasswd or a saved interface; see ConfigPathIsCredential().
        http_response_code(403);
        $status = "Invalid path";
    } else if (!file_exists($fullPath)) {
        $status = "File Not Found";
    } else if ($blobRefusal !== '') {
        $status = "Refusing to delete - " . $blobRefusal;
    } else if (is_dir($fullPath)) {
        removeDir($fullPath);
        $status = "OK";
        AN_FileDeleted($fullPath);
    } else {
        if (unlink($fullPath)) {
            $status = "OK";
            AN_FileDeleted($fullPath);
        } else {
            $errorDetails = error_get_last();
            $status = "Unable to delete file: " . ($errorDetails['message'] ?? 'Unknown');
        }
    }

    return json(array("status" => $status, "file" => $fileName, "dir" => $dirName));
}

/**
 * Emulates `fseek()` for positions beyond `PHP_INT_MAX` on 32-bit systems by
 * seeking to `PHP_INT_MAX` and then advancing in 8 KB chunks.
 *
 * @param resource $fp  File handle to seek.
 * @param string   $pos BC math string representing the byte offset to seek to.
 * @return void
 */
function emulated_fseek_for_big_files($fp, $pos)
{
    if (bccomp((string) PHP_INT_MAX, $pos, 0) > -1) {
        // small, do it natively
        fseek($fp, (int) $pos, SEEK_SET);
    } else {
        // crossing the 2G file size on 32BIT triggers an fseek error
        // Thus, we'll go to the end, read through the 2G, and then
        // start seeking again.  However, beyond 2G, we can also
        // only seek in 8K chunks which is definitely slower. :(
        fseek($fp, PHP_INT_MAX, SEEK_SET);
        fread($fp, 1); // get past fseek limitation
        $pos = bcsub(bcsub($pos, (string) PHP_INT_MAX), 1);

        $chunk = 8192 - 1; // get around weird 8KB limitation
        while ($pos) {
            if (bccomp((string) $chunk, $pos, 0) > -1) {
                fseek($fp, (int) $pos, SEEK_CUR);
                break;
            } else {
                fseek($fp, $chunk, SEEK_CUR);
                fread($fp, 1);
                $pos = bcsub($pos, (string) ($chunk + 1));
            }
        }
    }
}

/**
 * Upload file
 *
 * Handles chunked file uploads via `PATCH` (TUS-style). A `POST` to the same route
 * initiates the session and returns a unique upload ID. Each `PATCH` request
 * delivers a chunk identified by `Upload-Name`, `Upload-Offset`, and `Upload-Length`
 * headers; when all chunks arrive, the file is assembled.
 *
 * @route POST /api/file/{DirName}
 * @route PATCH /api/file/{DirName}
 * @response 200 Upload chunk received
 * ```json
 * {
 *   "status": "OK",
 *   "file": "block_driveways.xbkp",
 *   "dir": "uploads",
 *   "size": 1048576
 * }
 * ```
 */
function PatchFile()
{
    if ($_SERVER['REQUEST_METHOD'] === 'POST') {
        return uniqid("", true);
    }
    $dirName = params("DirName");
    $fileName = isset($_SERVER['HTTP_UPLOAD_NAME']) ? $_SERVER['HTTP_UPLOAD_NAME'] : '';
    if (!preg_match("//u", $fileName)) {
        $fileName = iconv("ISO-8859-1", 'UTF-8//TRANSLIT', $fileName);
    }
    $offset = isset($_SERVER['HTTP_UPLOAD_OFFSET']) ? $_SERVER['HTTP_UPLOAD_OFFSET'] : '';
    $length = isset($_SERVER['HTTP_UPLOAD_LENGTH']) ? $_SERVER['HTTP_UPLOAD_LENGTH'] : '';

    // The offset becomes part of a file name (<name>.patch.<offset>), so it
    // must be a plain number.
    if ($fileName === '' || !ctype_digit($offset) || !ctype_digit($length)) {
        http_response_code(400);
        return json(["status" => "Missing or invalid Upload-Name, Upload-Offset or Upload-Length"]);
    }
    $dir = MapDirectoryKey($dirName);
    if ($dir == "") { http_response_code(400); return json(["status"=>"Invalid Directory"]); }
    if (strpos($fileName, '..') !== false || strpos($fileName, '/') !== false || strpos($fileName, '\\') !== false) { http_response_code(400); return json(["status"=>"Invalid filename"]); }
    $fullPath = FilesValidatePathOrFail($dir, $fileName, true);

    // Assembling a large file on an SD card can outlast the default time
    // limit, and a browser that gives up must not leave it half written.
    @set_time_limit(0);
    ignore_user_abort(true);

    // Receive the chunk into a private file first, without holding the lock:
    // the body arrives at network speed and a cut-off body must never reach
    // the patch set. FilePond retries a failed chunk.
    $partPath = $fullPath . '.upload-' . bin2hex(random_bytes(6));
    $received = PatchFileReceiveChunk($partPath);
    if ($received === false) {
        @unlink($partPath);
        http_response_code(500);
        return json(array("status" => "failed", "file" => $fileName, "dir" => $dirName, "error" => "Could not store upload chunk"));
    }
    $expected = isset($_SERVER['CONTENT_LENGTH']) ? $_SERVER['CONTENT_LENGTH'] : '';
    if (ctype_digit($expected) && bccomp($received, $expected, 0) != 0) {
        @unlink($partPath);
        http_response_code(400);
        return json(array("status" => "failed", "file" => $fileName, "dir" => $dirName, "error" => "Upload chunk was incomplete"));
    }

    // Everything that touches the patch set or the target happens under one
    // lock per target: a retried chunk can arrive while the server is still
    // handling the original, and two uploads can share a name. The lock file
    // lives outside the media directory so it never shows up in a listing.
    $lockHandle = fopen(sys_get_temp_dir() . '/fpp-upload-' . md5($fullPath) . '.lock', 'c');
    if ($lockHandle === false || !flock($lockHandle, LOCK_EX)) {
        if ($lockHandle !== false) {
            fclose($lockHandle);
        }
        @unlink($partPath);
        http_response_code(500);
        return json(array("status" => "failed", "file" => $fileName, "dir" => $dirName, "error" => "Could not lock upload"));
    }
    try {
        return PatchFileAddChunk($dir, $dirName, $fileName, $fullPath, $partPath, $offset, $length);
    } finally {
        @unlink($partPath);
        flock($lockHandle, LOCK_UN);
        fclose($lockHandle);
    }
}

/**
 * Streams the request body into $path. Returns the number of bytes written as
 * a numeric string, or false if the body could not be read or stored.
 */
function PatchFileReceiveChunk($path)
{
    $in = fopen('php://input', 'rb');
    if ($in === false) {
        return false;
    }
    $out = fopen($path, 'xb');
    if ($out === false) {
        fclose($in);
        return false;
    }
    $written = "0";
    $ok = true;
    while (!feof($in)) {
        $data = fread($in, 1024 * 1024);
        if ($data === false) {
            $ok = false;
            break;
        }
        if ($data === '') {
            break;
        }
        if (fwrite($out, $data) !== strlen($data)) {
            $ok = false;
            break;
        }
        $written = bcadd($written, (string) strlen($data), 0);
    }
    fclose($in);
    if (!fclose($out)) {
        $ok = false;
    }
    return $ok ? $written : false;
}

/**
 * Escapes glob() metacharacters so a file name like "Song [Remix].fseq" is
 * matched literally.
 */
function PatchFileGlobEscape($path)
{
    return preg_replace('/([*?\[])/', '[$1]', $path);
}

/**
 * Adds a received chunk to the upload's patch set and, once every byte has
 * arrived, assembles the target file. Must be called with the upload lock held.
 */
function PatchFileAddChunk($dir, $dirName, $fileName, $fullPath, $partPath, $offset, $length)
{
    if (bccomp($offset, "0", 0) == 0) {
        // a new upload of this name starts over, drop anything left behind
        // by an earlier attempt
        foreach (glob(PatchFileGlobEscape($fullPath) . '.patch.*') ?: array() as $fn) {
            unlink($fn);
        }
    } else if (count(glob(PatchFileGlobEscape($fullPath) . '.patch.*') ?: array()) == 0) {
        // Chunks arrive in order starting at offset 0, so with no patches this
        // upload is not in progress: it is a late retry of a chunk whose upload
        // already finished, or its patches were cleared by a restart.
        foreach (array($fullPath . '.replace', $fullPath) as $done) {
            if (file_exists($done) && bccomp((string) real_filesize($done), $length, 0) == 0) {
                return json(array("status" => "OK", "file" => $fileName, "dir" => $dirName, "size" => $length));
            }
        }
        http_response_code(409);
        return json(array("status" => "failed", "file" => $fileName, "dir" => $dirName, "error" => "Upload is no longer in progress, please upload the file again"));
    }
    // A retried chunk replaces its earlier copy rather than being counted twice.
    if (!rename($partPath, $fullPath . '.patch.' . $offset)) {
        http_response_code(500);
        return json(array("status" => "failed", "file" => $fileName, "dir" => $dirName, "error" => "Could not store upload chunk"));
    }

    $offsets = array();
    $size = "0";
    foreach (glob(PatchFileGlobEscape($fullPath) . '.patch.*') ?: array() as $fn) {
        array_push($offsets, substr($fn, strlen($fullPath . '.patch.')));
        $size = bcadd($size, (string) real_filesize($fn), 0);
    }
    if (bccomp($size, $length, 0) != 0) {
        return json(array("status" => "OK", "file" => $fileName, "dir" => $dirName, "size" => $size));
    }

    // sort by offset so we can just continuously write and not have to seek
    usort($offsets, "bccomp");

    $error = PatchFileAssemble($fullPath, $offsets, $length);
    if ($error !== null) {
        // the patches are kept, so FilePond's retry of this last chunk
        // assembles again
        http_response_code(500);
        return json(array("status" => "failed", "file" => $fileName, "dir" => $dirName, "size" => $size, "error" => $error));
    }
    foreach ($offsets as $patchOffset) {
        unlink($fullPath . '.patch.' . $patchOffset);
    }

    if ($dirName != "upload" && $dirName != "uploads") {
        // uploads to the upload directory will have this called during MoveFile
        CallPluginFileUploaded($dir, $fileName);
    }
    return json(array("status" => "OK", "file" => $fileName, "dir" => $dirName, "size" => $size));
}

/**
 * Concatenates the patches (sorted offsets) into the target. A sequence that
 * fppd has locked is assembled as <name>.replace.part and renamed to
 * <name>.replace, which fppd swaps in when it next opens or closes the
 * sequence. Returns null on success or an error message.
 */
function PatchFileAssemble($fullPath, $offsets, $length)
{
    $outPath = $fullPath;
    if (file_exists($fullPath)) {
        $out = fopen($fullPath, 'r+b');
        if ($out === false) {
            return "Could not open file for writing";
        }
        $wouldBlock = false;
        if (flock($out, LOCK_EX | LOCK_NB, $wouldBlock)) {
            ftruncate($out, 0);
        } else {
            fclose($out);
            if (!str_ends_with($fullPath, ".fseq")) {
                return "Could not lock file for writing";
            }
            // fppd swaps <name>.replace in as soon as it sees one, so it is
            // written under another name and renamed once it is complete
            $outPath = $fullPath . '.replace.part';
            $out = fopen($outPath, 'w+b');
            if ($out === false) {
                return "Could not open file for writing";
            }
            flock($out, LOCK_EX);
        }
    } else {
        error_log("Creating new file $fullPath");
        $out = fopen($fullPath, 'w+b');
        if ($out === false) {
            return "Could not create file";
        }
        flock($out, LOCK_EX);
    }

    $error = null;
    $written = "0";
    foreach ($offsets as $patchOffset) {
        $in = fopen($fullPath . '.patch.' . $patchOffset, 'rb');
        if ($in === false) {
            $error = "Could not read upload chunk";
            break;
        }
        while ($error === null && !feof($in)) {
            $data = fread($in, 1024 * 1024);
            if ($data === false) {
                $error = "Could not read upload chunk";
            } else if ($data !== '' && fwrite($out, $data) !== strlen($data)) {
                $error = "Could not write file (disk full?)";
            } else {
                $written = bcadd($written, (string) strlen($data), 0);
            }
        }
        fclose($in);
        if ($error !== null) {
            break;
        }
    }
    if ($error === null && bccomp($written, $length, 0) != 0) {
        $error = "Assembled file is the wrong size";
    }
    flock($out, LOCK_UN);
    if (!fclose($out) && $error === null) {
        $error = "Could not write file (disk full?)";
    }
    if ($error === null && $outPath !== $fullPath && !rename($outPath, $fullPath . '.replace')) {
        $error = "Could not store the file";
    }
    if ($error !== null && $outPath !== $fullPath) {
        // never leave a partial replacement for fppd to swap in
        @unlink($outPath);
    }
    if ($error === null && $outPath === $fullPath) {
        // one left by an earlier upload is older than this one
        @unlink($fullPath . '.replace');
    }
    return $error;
}

/**
 * Upload file to directory
 *
 * Uploads a file to the specified media directory.
 *
 * @route POST /api/file/{DirName}/{Name}
 * @param int bs Block size used for fragmented uploads
 * @param int sb Starting block index used for fragmented uploads
 * @response 200 File uploaded successfully
 * ```json
 * {
 *   "status": "OK",
 *   "file": "beepbeep.fseq",
 *   "dir": "sequences"
 * }
 * ```
 */
function PostFile()
{
    $status = "OK";
    $dirName = params("DirName");
    $fileName = params("Name");
    if (strpos($fileName, '..') !== false || strpos($fileName, '/') !== false || strpos($fileName, '\\') !== false) { http_response_code(400); return json(["status"=>"Invalid filename"]); }

    $dir = MapDirectoryKey($dirName);
    if ($dir == "") {
        $status = "Invalid Directory";
        return json(array("status" => $status, "file" => $fileName, "dir" => $dirName, "written" => 0, "size" => 0, "offset" => 0));
    }
    $fullPath = FilesValidatePathOrFail($dir, $fileName, true);
    $size = 0;
    $totalSize = 0;
    $offset = 0;
    {
        $fpIn = fopen("php://input", 'rb');
        $mode = "w";
        if (isset($_REQUEST["sb"])) {
            $mode = "c+";
        }
        $fpOut = fopen($fullPath, $mode);

        flock($fpOut, LOCK_EX);

        fseek($fpOut, 0, SEEK_SET);
        if (isset($_REQUEST["sb"])) {
            // these parameters cannot be >2GB on 32bit systems so using startBlock * blockSize to
            // move beyond 2GB limit with SEEK_CUR
            $startBlock = isset($_REQUEST["sb"]) ? $_REQUEST["sb"] : 0;
            $blockSize = isset($_REQUEST["bs"]) ? $_REQUEST["bs"] : 0;
            $offset = bcmul($startBlock, $blockSize, 0);
            if ($offset > 0) {
                emulated_fseek_for_big_files($fpOut, $offset);
                $totalSize = bcadd($totalSize, $offset, 0);
            }
        }
        while (!feof($fpIn)) {
            $read = fread($fpIn, 64 * 1024); //64K blocks, (in actuality, Apache will likely send in 16K blocks)
            $written = fwrite($fpOut, $read);
            $size = bcadd($size, $written, 0);
        }
        $totalSize = bcadd($totalSize, $size, 0);

        fflush($fpOut);
        flock($fpOut, LOCK_UN);
        fclose($fpOut);
        fclose($fpIn);
    }
    //error_log("Done Uploading file " . $fullPath . "   Status: " . $status . "    Size: " . $totalSize . "   Written: " . $size . "   Offset: " . $offset);
    return json(array("status" => $status, "file" => $fileName, "dir" => $dirName, "written" => $size, "size" => $totalSize, "offset" => $offset));
}

/**
 * Appends a file detail entry to a list array. Includes name, mtime, size,
 * and (for `music`/`video` directories) playtime from the duration cache
 * (null when not yet cached).
 *
 * @param array  &$list    The list to append the file entry to.
 * @param string $dirName  Absolute path to the directory containing the file.
 * @param string $fileName Relative filename within the directory.
 * @param string $prefix   Optional prefix to prepend to the returned filename.
 * @return void
 */
function GetFileInfo(&$list, $dirName, $fileName, $prefix = '')
{
    $fileFullName = $dirName . '/' . $fileName;
    $filesize = real_filesize($fileFullName);
    if (intval($filesize) < PHP_INT_MAX) {
        $filesize = intval($filesize);
    }
    $current = array();
    $current["name"] = $prefix . $fileName;
    $current["mtime"] = date('m/d/y  h:i A', filemtime($fileFullName));
    $current["sizeBytes"] = $filesize;
    $current["sizeHuman"] = human_filesize($fileFullName);

    if (strpos(strtolower($dirName), "music") !== false || strpos(strtolower($dirName), "video") !== false) {

        // Cache only; see GetFilesHelper() for why we never probe here.
        $cache_duration = media_duration_cache($fileName, null, $filesize);
        if ($cache_duration !== null) {
            $current["playtimeSeconds"] = human_playtime($cache_duration);
        } else {
            $current["playtimeSeconds"] = null;
        }

    }
    array_push($list, $current);
}

/**
 * Create subdirectory
 *
 * Creates a subdirectory inside the specified media directory.
 *
 * @route POST /api/dir/{DirName}/{SubDir}
 * @response 200 Subdirectory created
 * ```json
 * {
 *   "status": "OK",
 *   "subdir": "mySubDir",
 *   "dir": "sequences"
 * }
 * ```
 */
function CreateDir()
{
    $status = "Unable to create directory";
    $dirName = params("DirName");
    $subDir = params("SubDir");
    $sanitized = sanitizeFilename($subDir);
    $dir = MapDirectoryKey($dirName);
    $fullPath = "$dir/$subDir";

    if ($sanitized != $subDir) {
        $status = "Invalid subdirectory name";
    } else if ($dir == "") {
        $status = "Invalid Directory";
    } else if (file_exists($fullPath)) {
        $status = "Subdirectory already exists";
    } else {
        if (mkdir($fullPath)) {
            chmod($fullPath, 0755);
            $status = "OK";
        } else {
            $status = "Unable to delete file";
        }
    }

    return json(array("status" => $status, "subdir" => $subDir, "dir" => $dirName));
}

/**
 * Delete empty subdirectory
 *
 * Deletes an empty subdirectory from the specified media directory.
 *
 * @route DELETE /api/dir/{DirName}/{SubDir}
 * @response 200 Subdirectory deleted
 * ```json
 * {
 *   "status": "OK",
 *   "subdir": "mySubDir",
 *   "dir": "sequences"
 * }
 * ```
 */
function DeleteDir()
{
    $status = "SubDir not found";
    $dirName = params("DirName");
    $subDir = params("SubDir");
    $sanitized = sanitizeFilename($subDir);
    $dir = MapDirectoryKey($dirName);
    $fullPath = "$dir/$subDir";

    if ($sanitized != $subDir) {
        $status = "Invalid subdirectory name";
    } else if ($dir == "") {
        $status = "Invalid Directory";
    } else if (!file_exists($fullPath)) {
        $status = "Subdirectory '$subDir' does not exist";
    } else {
        if (rmdir($fullPath)) {
            $status = "OK";
        } else {
            $status = "Unable to delete subdirectory, does it contain any files?";
        }
    }

    return json(array("status" => $status, "subdir" => $subDir, "dir" => $dirName));
}

/**
 * Stream tail of file
 *
 * Streams the tail of a log file using Server-Sent Events (SSE). Only works
 * for files in the `logs` directory.
 *
 * @route GET /api/file/{DirName}/tailfollow/*
 * @param int lines Number of existing lines to seed into the stream, from 1 to 500, default 50
 * @response 200 Success
 * ```text
 * [Content-Type: text/event-stream]
 * [12-May-2026 01:24:10] NOTICE: fpm is running, pid 80
 * [12-May-2026 01:24:10] NOTICE: ready to handle connections
 * ```
 * @response 403 Forbidden directory
 * ```text
 * Tail follow is only allowed for log files.
 * ```
 * @response 403 Forbidden filename
 * ```text
 * Invalid file path.
 * ```
 * @response 404 File not found
 * ```text
 * File not found: <filename>
 * ```
 */
function TailFollowFile()
{
    $dirName = params("DirName");
    $fileName = params(0);

    // Only allow for Logs directory
    if (strtolower($dirName) != "logs") {
        http_response_code(403);
        echo "Tail follow is only allowed for log files.";
        return;
    }

    $dir = MapDirectoryKey($dirName);

    if ($dir == "") {
        http_response_code(403);
        echo "Invalid directory.";
        return;
    }

    if (substr($fileName, 0, 8) == "var/log/") {
        $dir = "/var/log";
        $fileName = substr($fileName, 8);
    }

    $fullPath = $dir . '/' . $fileName;

    // Validate path to prevent directory traversal
    $realDir = realpath($dir);
    $realPath = realpath($fullPath);

    if (!$realDir || !$realPath || !PathIsWithin($realPath, $realDir)) {
        http_response_code(403);
        echo "Invalid file path.";
        return;
    }

    if (!is_file($realPath)) {
        http_response_code(404);
        echo "File not found: $fileName";
        return;
    }

    $lines = 50;
    if (isset($_GET['lines'])) {
        $lines = intval($_GET['lines']);
        if ($lines < 1)
            $lines = 1;
        if ($lines > 500)
            $lines = 500;
    }

    // Set up SSE headers BEFORE disabling output buffering. DisableOutputBuffering()
    // ends with flush(), which commits the HTTP response headers to the client. If the
    // Content-Type isn't set to text/event-stream before that flush, it stays the
    // default text/html and the browser's EventSource rejects the stream immediately
    // ("Connection error or stream ended").
    header('Content-Type: text/event-stream');
    header('Cache-Control: no-cache');
    header('Connection: keep-alive');
    header('X-Accel-Buffering: no');
    DisableOutputBuffering();

    // Open tail process with timeout wrapper to prevent orphaned processes
    $descriptorspec = array(
        0 => array("pipe", "r"),
        1 => array("pipe", "w"),
        2 => array("file", "/dev/null", "w")
    );

    // Wrap tail in timeout to kill process after 5 minutes of inactivity
    $cmd = "timeout 300 tail -n " . $lines . " -f " . escapeshellarg($realPath) . " 2>&1";
    $process = proc_open($cmd, $descriptorspec, $pipes);

    if (!is_resource($process)) {
        echo "event: error\n";
        echo "data: Failed to start tail process\n\n";
        flush();
        return;
    }

    fclose($pipes[0]);
    stream_set_blocking($pipes[1], false);

    $buffer = '';
    $lastSend = microtime(true);
    $startTime = microtime(true);
    $lastActivity = microtime(true);
    $heartbeatInterval = 30; // Send heartbeat every 30 seconds

    while (!feof($pipes[1])) {
        $read = array($pipes[1]);
        $write = $except = null;

        if (stream_select($read, $write, $except, 0, 100000)) {
            $data = fread($pipes[1], 8192);
            if ($data !== false && strlen($data) > 0) {
                $buffer .= $data;
                $lastActivity = microtime(true);
            }
        }

        $now = microtime(true);

        // Send buffered data every 100ms or if buffer is large, whole lines
        // only: the page shows each event's data as lines of its own, so a
        // line split across two sends showed as two. A last line with no
        // newline yet goes once the file has been quiet for a second.
        if ((strlen($buffer) > 0 && ($now - $lastSend) > 0.1) || strlen($buffer) > 4096) {
            $end = strrpos($buffer, "\n");
            if ($end !== false || ($now - $lastActivity) > 1) {
                $send = ($end === false) ? $buffer : substr($buffer, 0, $end);
                $buffer = ($end === false) ? '' : substr($buffer, $end + 1);
                // SSE format: each line must be prefixed with "data: "
                $lines = explode("\n", $send);
                foreach ($lines as $line) {
                    echo "data: " . $line . "\n";
                }
                echo "\n";
                flush();
                $lastSend = $now;
            }
        }

        // Send periodic heartbeat to keep connection alive and detect disconnects
        if (($now - $lastSend) > $heartbeatInterval) {
            echo ": heartbeat\n\n";
            flush();
            $lastSend = $now;
        }

        // Check connection status more aggressively
        if (connection_aborted()) {
            break;
        }

        // Additional check: try to detect broken connection by checking output buffer
        if (@ob_get_level() > 0) {
            @ob_flush();
        }
        @flush();
    }

    // Cleanup
    fclose($pipes[1]);
    proc_terminate($process);
    proc_close($process);
}
