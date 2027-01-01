<?php
// config/virtualdisplaymap, for the 2D and the 3D Virtual Display: a line with
// the preview's "width,height", then a line per pixel. fppd's reader is
// InitializePixelMap() in src/channeloutput/VirtualDisplayBase.cpp.

// The next line that is not blank and not a comment, or false at the end.
function NextVirtualDisplayMapLine($f)
{
    while (($line = fgets($f)) !== false) {
        if (trim($line) !== '' && $line[0] !== '#') {
            return trim($line);
        }
    }
    return false;
}

// The preview's array(width, height), or null when the map does not start with
// one: an empty or damaged file.
function ReadVirtualDisplayMapSize($f)
{
    $size = explode(',', (string) NextVirtualDisplayMapLine($f));
    if (count($size) < 2 || !is_numeric($size[0]) || !is_numeric($size[1]) || $size[0] <= 0 || $size[1] <= 0) {
        return null;
    }
    return array($size[0], $size[1]);
}

// Whether the entries of a line start with a pixel's place: x, y and z.
function IsVirtualDisplayMapPixel($entry)
{
    return count($entry) >= 3 && is_numeric($entry[0]) && is_numeric($entry[1]) && is_numeric($entry[2]);
}

// What the page tells the user about a map that shows no pixels, or '' when
// the map has some.
function VirtualDisplayMapProblem($mapFile)
{
    $problem = 'The pixel map on this device is empty or damaged, so no pixels are shown.';
    if (!file_exists($mapFile)) {
        $problem = 'There is no pixel map on this device, so no pixels are shown.';
    } else if ($f = @fopen($mapFile, 'r')) {
        if (ReadVirtualDisplayMapSize($f)) {
            $line = NextVirtualDisplayMapLine($f);
            if ($line === false) {
                // What xLights uploads when no model is in its Default preview.
                $problem = "The pixel map on this device has no pixels. xLights only puts models in it whose 'Preview' is 'Default'.";
            }
            while ($line !== false) {
                if (IsVirtualDisplayMapPixel(explode(',', $line))) {
                    fclose($f);
                    return '';
                }
                $line = NextVirtualDisplayMapLine($f);
            }
        }
        fclose($f);
    }
    return $problem . " Your pixel map is uploaded from xLights via FPP Connect by ticking the 'Models' checkbox for this device (it is saved as 'virtualdisplaymap' in FPP's configuration directory).";
}
