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

#include "fpp-pch.h"

#include "VideoMask.h"

#if __has_include(<xf86drm.h>)

#include <Magick++/Exception.h>
#include <Magick++/Geometry.h>
#include <Magick++/Image.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <sys/mman.h>
#include <sys/stat.h>
#include <vector>

#include <libdrm/drm.h>
#include <libdrm/drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../log.h"
#include "../settings.h"
#include "DrmCards.h"
#include "mediaoutput.h"

namespace VideoMask {

namespace {

// Which image, at which version and size: what a loaded mask is good for.
struct ImageKey {
    std::string path;
    int64_t mtimeNs = 0;
    int64_t size = 0;
    int width = 0;
    int height = 0;
    bool operator==(const ImageKey&) const = default;
};

struct Buffer {
    uint32_t handle = 0;
    uint32_t fbId = 0;
};

struct Output {
    std::string cardPath;
    int connectorId = 0;
    int users = 0;
    int fd = -1; // the card's shared fd, a DrmCards::Acquire() ref
    uint32_t planeId = 0;
    uint32_t crtcId = 0;
    uint32_t zposProp = 0; // set only when zpos was changed
    uint64_t oldZpos = 0;
    Buffer buffer;
    ImageKey shown;
};

// Taken before drmMasterLock.
std::mutex s_lock;
std::map<std::string, Output> s_outputs;

// The last image decoded, premultiplied ARGB8888.  Pipelines that take a new
// lease for each track would otherwise decode it at the start of every video.
ImageKey s_cachedKey;
std::vector<uint8_t> s_cachedPixels;

std::string KeyFor(const std::string& cardPath, int connectorId) {
    return cardPath + ":" + std::to_string(connectorId);
}

std::string MaskPath() {
    std::string name = getSetting("VideoMask");
    if (name.empty() || name.find("..") != std::string::npos) {
        return "";
    }
    return FPP_DIR_IMAGE("/" + name);
}

bool LoadImage(const ImageKey& key) {
    if (!s_cachedPixels.empty() && s_cachedKey == key) {
        return true;
    }
    size_t count = (size_t)key.width * key.height;
    std::vector<uint8_t> px(count * 4);
    try {
        Magick::Image image;
        try {
            image.read(key.path);
        } catch (const Magick::Warning& w) {
            // Read all the same: an odd colour profile, for example.
            LogDebug(VB_MEDIAOUT, "VideoMask: %s: %s\n", key.path.c_str(), w.what());
        }
        if ((int)image.columns() != key.width || (int)image.rows() != key.height) {
            LogWarn(VB_MEDIAOUT, "VideoMask: %s is %dx%d, stretching it to the display's %dx%d\n",
                    key.path.c_str(), (int)image.columns(), (int)image.rows(), key.width, key.height);
            Magick::Geometry g(key.width, key.height);
            g.aspect(true);
            image.resize(g);
        }
        // Gives an image without an alpha channel an opaque one.
        image.matte(true);
        // DRM's ARGB8888 is little endian: B, G, R, A in memory.
        image.write(0, 0, key.width, key.height, "BGRA", Magick::CharPixel, px.data());
    } catch (const std::exception& e) {
        LogErr(VB_MEDIAOUT, "VideoMask: could not read %s: %s\n", key.path.c_str(), e.what());
        return false;
    }

    bool transparency = false;
    for (size_t i = 0; i < count && !transparency; i++) {
        transparency = px[i * 4 + 3] != 255;
    }
    for (size_t i = 0; i < count; i++) {
        uint8_t* p = &px[i * 4];
        if (transparency) {
            // The plane's default blend mode expects premultiplied colour.
            for (int c = 0; c < 3; c++) {
                p[c] = (uint8_t)((p[c] * p[3] + 127) / 255);
            }
        } else {
            int luma = (p[0] * 29 + p[1] * 150 + p[2] * 77) >> 8;
            p[0] = p[1] = p[2] = 0;
            p[3] = (uint8_t)(255 - luma);
        }
    }
    s_cachedPixels = std::move(px);
    s_cachedKey = key;
    return true;
}

void DestroyBuffer(int fd, Buffer& buf) {
    if (buf.fbId) {
        drmModeRmFB(fd, buf.fbId);
    }
    if (buf.handle) {
        struct drm_mode_destroy_dumb dreq = {};
        dreq.handle = buf.handle;
        drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
    }
    buf = Buffer();
}

// A framebuffer holding the cached image.
bool CreateBuffer(int fd, int width, int height, Buffer& buf) {
    struct drm_mode_create_dumb creq = {};
    creq.width = width;
    creq.height = height;
    creq.bpp = 32;
    if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0) {
        return false;
    }
    buf.handle = creq.handle;

    struct drm_mode_map_dumb mreq = {};
    mreq.handle = creq.handle;
    void* mapped = MAP_FAILED;
    if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) == 0) {
        mapped = mmap(nullptr, creq.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mreq.offset);
    }
    if (mapped == MAP_FAILED) {
        DestroyBuffer(fd, buf);
        return false;
    }
    for (int y = 0; y < height; y++) {
        memcpy((uint8_t*)mapped + (size_t)y * creq.pitch, &s_cachedPixels[(size_t)y * width * 4], (size_t)width * 4);
    }
    munmap(mapped, creq.size);

    uint32_t handles[4] = { creq.handle, 0, 0, 0 };
    uint32_t pitches[4] = { creq.pitch, 0, 0, 0 };
    uint32_t offsets[4] = { 0, 0, 0, 0 };
    if (drmModeAddFB2(fd, width, height, DRM_FORMAT_ARGB8888, handles, pitches, offsets, &buf.fbId, 0) != 0) {
        buf.fbId = 0;
        DestroyBuffer(fd, buf);
        return false;
    }
    return true;
}

// The CRTC driving a connector, and its mode.  Caller holds drmMasterLock.
bool FindCrtc(int fd, int connectorId, uint32_t& crtcId, int& crtcIndex, int& width, int& height) {
    crtcId = 0;
    crtcIndex = -1;
    if (drmModeConnectorPtr conn = drmModeGetConnectorCurrent(fd, connectorId)) {
        if (conn->encoder_id) {
            if (drmModeEncoderPtr enc = drmModeGetEncoder(fd, conn->encoder_id)) {
                crtcId = enc->crtc_id;
                drmModeFreeEncoder(enc);
            }
        }
        drmModeFreeConnector(conn);
    }
    if (!crtcId) {
        return false;
    }
    bool haveMode = false;
    if (drmModeCrtcPtr crtc = drmModeGetCrtc(fd, crtcId)) {
        if (crtc->mode_valid) {
            width = crtc->mode.hdisplay;
            height = crtc->mode.vdisplay;
            haveMode = true;
        }
        drmModeFreeCrtc(crtc);
    }
    if (drmModeResPtr res = drmModeGetResources(fd)) {
        for (int i = 0; i < res->count_crtcs; i++) {
            if (res->crtcs[i] == crtcId) {
                crtcIndex = i;
            }
        }
        drmModeFreeResources(res);
    }
    return haveMode && crtcIndex >= 0;
}

// Calls fn(property, value) for each property of a plane.
template<typename F>
void ForEachPlaneProp(int fd, uint32_t planeId, F&& fn) {
    drmModeObjectPropertiesPtr props = drmModeObjectGetProperties(fd, planeId, DRM_MODE_OBJECT_PLANE);
    if (!props) {
        return;
    }
    for (uint32_t i = 0; i < props->count_props; i++) {
        if (drmModePropertyPtr prop = drmModeGetProperty(fd, props->props[i])) {
            fn(prop, props->prop_values[i]);
            drmModeFreeProperty(prop);
        }
    }
    drmModeFreeObjectProperties(props);
}

// A free overlay plane that can blend over this CRTC, or 0.  The highest one,
// as planes of equal zpos stack by id.  Caller holds drmMasterLock.
uint32_t FindPlane(int fd, int crtcIndex) {
    uint32_t found = 0;
    drmModePlaneResPtr planes = drmModeGetPlaneResources(fd);
    if (!planes) {
        return 0;
    }
    for (uint32_t i = 0; i < planes->count_planes; i++) {
        drmModePlanePtr plane = drmModeGetPlane(fd, planes->planes[i]);
        if (!plane) {
            continue;
        }
        bool argb = false;
        for (uint32_t f = 0; f < plane->count_formats; f++) {
            argb = argb || plane->formats[f] == DRM_FORMAT_ARGB8888;
        }
        if (argb && !plane->crtc_id && (plane->possible_crtcs & (1u << crtcIndex)) &&
            plane->plane_id > found && !DrmCards::InUse(fd, plane->plane_id)) {
            uint64_t type = DRM_PLANE_TYPE_PRIMARY;
            ForEachPlaneProp(fd, plane->plane_id, [&type](drmModePropertyPtr prop, uint64_t value) {
                if (!strcmp(prop->name, "type")) {
                    type = value;
                }
            });
            if (type == DRM_PLANE_TYPE_OVERLAY) {
                found = plane->plane_id;
            }
        }
        drmModeFreePlane(plane);
    }
    drmModeFreePlaneResources(planes);
    return found;
}

// Above the video's plane.  Caller holds drmMasterLock.
void RaiseToTop(Output& out) {
    ForEachPlaneProp(out.fd, out.planeId, [&out](drmModePropertyPtr prop, uint64_t value) {
        if (!strcmp(prop->name, "zpos") && !(prop->flags & DRM_MODE_PROP_IMMUTABLE) &&
            prop->count_values >= 2 && value != prop->values[1] &&
            drmModeObjectSetProperty(out.fd, out.planeId, DRM_MODE_OBJECT_PLANE, prop->prop_id, prop->values[1]) == 0) {
            out.zposProp = prop->prop_id;
            out.oldZpos = value;
        }
    });
}

// Gives the plane back.  Caller holds drmMasterLock.
void DropPlane(Output& out) {
    if (out.zposProp) {
        drmModeObjectSetProperty(out.fd, out.planeId, DRM_MODE_OBJECT_PLANE, out.zposProp, out.oldZpos);
        out.zposProp = 0;
    }
    DrmCards::Unclaim(out.fd, out.planeId);
    out.planeId = 0;
}

// Caller holds s_lock.
void Remove(Output& out) {
    if (out.planeId) {
        std::lock_guard<std::mutex> master(drmMasterLock);
        drmModeSetPlane(out.fd, out.planeId, out.crtcId, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        DestroyBuffer(out.fd, out.buffer);
        DropPlane(out);
        LogDebug(VB_MEDIAOUT, "VideoMask: removed from connector %d\n", out.connectorId);
    }
    if (out.fd >= 0) {
        DrmCards::Release(out.cardPath);
        out.fd = -1;
    }
    out.crtcId = 0;
    out.shown = ImageKey();
}

// Caller holds s_lock.
void Apply(Output& out) {
    ImageKey key;
    key.path = MaskPath();
    if (key.path.empty()) {
        Remove(out);
        return;
    }
    struct stat st = {};
    if (stat(key.path.c_str(), &st) != 0) {
        // Whatever is up stays: the file may be in the middle of being replaced.
        LogErr(VB_MEDIAOUT, "VideoMask: %s not found\n", key.path.c_str());
        return;
    }
    key.mtimeNs = (int64_t)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
    key.size = st.st_size;

    if (out.fd < 0) {
        out.fd = DrmCards::Acquire(out.cardPath);
        if (out.fd < 0) {
            return;
        }
    }
    uint32_t crtcId = 0;
    int crtcIndex = -1;
    bool haveMode;
    {
        std::lock_guard<std::mutex> master(drmMasterLock);
        haveMode = FindCrtc(out.fd, out.connectorId, crtcId, crtcIndex, key.width, key.height);
    }
    if (!haveMode) {
        LogWarn(VB_MEDIAOUT, "VideoMask: connector %d has no display mode set yet; no mask for this video\n", out.connectorId);
        return;
    }
    if (out.planeId && out.crtcId == crtcId && out.shown == key) {
        return;
    }
    // Decoding takes a while: not under drmMasterLock.
    if (!LoadImage(key)) {
        return;
    }

    std::lock_guard<std::mutex> master(drmMasterLock);
    Buffer buf;
    if (!CreateBuffer(out.fd, key.width, key.height, buf)) {
        LogErr(VB_MEDIAOUT, "VideoMask: could not create a %dx%d buffer: %s\n", key.width, key.height, strerror(errno));
        return;
    }
    bool newPlane = !out.planeId;
    if (newPlane) {
        out.planeId = FindPlane(out.fd, crtcIndex);
        if (!out.planeId) {
            LogErr(VB_MEDIAOUT, "VideoMask: no free display plane for connector %d\n", out.connectorId);
            DestroyBuffer(out.fd, buf);
            return;
        }
        // Keeps the framebuffer outputs and later leases off it.
        DrmCards::Claim(out.fd, out.planeId);
        DrmCards::EnsureMaster(out.fd);
        RaiseToTop(out);
    }
    // The connector and CRTC are leased to a kmssink, but the lessor -- this
    // fd -- keeps its access to them.
    if (drmModeSetPlane(out.fd, out.planeId, crtcId, buf.fbId, 0,
                        0, 0, key.width, key.height,
                        0, 0, (uint32_t)key.width << 16, (uint32_t)key.height << 16) != 0) {
        LogErr(VB_MEDIAOUT, "VideoMask: display refused the mask on plane %u: %s\n", out.planeId, strerror(errno));
        DestroyBuffer(out.fd, buf);
        if (newPlane) {
            DropPlane(out);
        }
        return;
    }
    DestroyBuffer(out.fd, out.buffer);
    out.buffer = buf;
    out.crtcId = crtcId;
    out.shown = key;
    LogInfo(VB_MEDIAOUT, "VideoMask: %s on connector %d, plane %u, %dx%d\n",
            key.path.c_str(), out.connectorId, out.planeId, key.width, key.height);
}

} // namespace

void Show(const std::string& cardPath, int connectorId) {
    std::lock_guard<std::mutex> lock(s_lock);
    Output& out = s_outputs[KeyFor(cardPath, connectorId)];
    out.cardPath = cardPath;
    out.connectorId = connectorId;
    out.users++;
    Apply(out);
}

void Hide(const std::string& cardPath, int connectorId) {
    std::lock_guard<std::mutex> lock(s_lock);
    auto it = s_outputs.find(KeyFor(cardPath, connectorId));
    if (it == s_outputs.end() || --it->second.users > 0) {
        return;
    }
    Remove(it->second);
    s_outputs.erase(it);
}

void Refresh() {
    std::lock_guard<std::mutex> lock(s_lock);
    for (auto& [key, out] : s_outputs) {
        Apply(out);
    }
}

} // namespace VideoMask

#else // no libdrm (macOS)

namespace VideoMask {
void Show(const std::string&, int) {}
void Hide(const std::string&, int) {}
void Refresh() {}
} // namespace VideoMask

#endif
