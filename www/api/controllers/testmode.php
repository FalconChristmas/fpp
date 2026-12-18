<?

require_once '../commandsocket.php';

/**
 * Get Test Mode state
 *
 * Returns the current Test Mode configuration for this instance.
 *
 * @badge "FPP REQUIRED" critical
 * @route GET /api/testmode
 * @response 200 Current Test Mode configuration
 * ```json
 * {
 *   "mode": "RGBChase",
 *   "subMode": "RGBChase-RGB",
 *   "cycleMS": 1000,
 *   "colorPattern": "FF000000FF000000FF",
 *   "enabled": 1,
 *   "channelSet": "1-520",
 *   "channelSetType": "channelRange"
 * }
 * ```
 */
function testMode_Get()
{
	// Over HTTP, not the command socket: the socket's reply is capped at
	// 1500 bytes, and an Output Specific test carries its output's whole
	// config, so a long one came back cut off and read as null (off).
	$ctx = stream_context_create(array('http' => array('method' => 'GET',
		'timeout' => 5, 'ignore_errors' => true)));
	$reply = @file_get_contents('http://127.0.0.1:32322/fppd/testing', false, $ctx);
	$data = ($reply === false) ? null : json_decode($reply);
	return json(is_object($data) && property_exists($data, 'config') ? $data->config : null);
}

/**
 * Set Test Mode configuration
 *
 * Sets the current Test Mode configuration for this instance.
 *
 * @badge "FPP REQUIRED" critical
 * @route POST /api/testmode
 * @body {"mode": "RGBChase", "subMode": "RGBChase-RGB", "cycleMS": 1000, "colorPattern": "FF000000FF000000FF", "enabled": 1, "channelSet": "1-520", "channelSetType": "channelRange"}
 * @response 200 Test mode updated successfully
 * ```json
 * { "status": "OK" }
 * ```
 */
function testMode_Set()
{
    $json = strval(file_get_contents('php://input'));

    // the body is forwarded to fppd as-is, so make sure it is at least a JSON
    // object before handing it over
    if (!is_array(json_decode($json, true))) {
        return json(array("status" => "ERROR: Invalid JSON body"));
    }

    SendCommand(sprintf("SetTestMode,%s", $json));
    return json(array("status" => "OK"));
}

?>
