#pragma once
/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2026 by the Falcon Player Developers.
 *
 * The Falcon Player (FPP) is free software, and is covered under
 * multiple Open Source licenses.  Please see the included 'LICENSES'
 * file for descriptions of what files are covered by each license.
 *
 * This source file is covered under the LGPL v2.1 as described in the
 * included LICENSE.LGPL file.
 */

#include <string>

// A still image (the "VideoMask" setting, a file in the images directory) kept
// on a DRM plane of its own above the video on an HDMI output, for projection
// mapping.  The display hardware blends it, so the video's frames are never
// touched and stay zero-copy.
//
// Where the image is transparent the video shows; where it is opaque the image
// (normally black) does.  An image with no transparency at all is read as a
// black and white mask instead: white shows the video, black hides it.
//
// Driven by DrmCards: every kmssink takes a lease on its connector first, so
// the mask is up before the first frame, whichever pipeline plays the video.
// Callers must not hold drmMasterLock.
namespace VideoMask {

// Media took / gave back a connector.  Calls pair up, and nest.
void Show(const std::string& cardPath, int connectorId);
void Hide(const std::string& cardPath, int connectorId);

// Pick up a changed setting or image file on the outputs showing media now.
// Cheap when nothing changed.
void Refresh();

} // namespace VideoMask
