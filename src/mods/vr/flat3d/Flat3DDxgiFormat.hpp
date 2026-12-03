#pragma once

// DXGI format facts shared by the 3D Display compositors (D3D11 and D3D12) and
// their components: the typed view of a typeless format, which formats a texture
// copy may cross, and the backbuffer's kind for the HDR output encoding
// (Flat3DHdr.hpp). Only <dxgiformat.h>, so it is unit-tested with the HDR
// policy (tests/Flat3DHdrTests.cpp).

#include <cstdint>

#include <dxgiformat.h>

#include "Flat3DHdr.hpp"

namespace vrmod::flat3d {

// View format for typeless (or already-typed) color formats.
inline DXGI_FORMAT view_format_for(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return fmt;
    }
}

// The families a texture copy (CopyTextureRegion / CopySubresourceRegion) stays
// within: D3D copies only inside one typeless group. The 8-bit RGBA and BGRA
// layouts count as ONE family here: those are the copies the stereo path has
// always made between the engine's 8-bit targets, and they stay as they were.
// Every format outside the three families is Other and never called a mismatch.
enum class CopyFamily : uint8_t {
    Other,
    Rgba8,   // R8G8B8A8_* / B8G8R8A8_* / B8G8R8X8_*
    Rgb10A2, // R10G10B10A2_*
    Rgba16,  // R16G16B16A16_*
};

inline CopyFamily copy_family_of(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return CopyFamily::Rgba8;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UINT:
        return CopyFamily::Rgb10A2;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
        return CopyFamily::Rgba16;
    default:
        return CopyFamily::Other;
    }
}

// A copy between a and b would cross two known families (an 8-bit Native Stereo
// Fix capture next to a 10-bit stereo target): invalid, so it is not issued.
inline bool copy_families_differ(DXGI_FORMAT a, DXGI_FORMAT b) {
    const auto fa = copy_family_of(a);
    const auto fb = copy_family_of(b);
    return fa != CopyFamily::Other && fb != CopyFamily::Other && fa != fb;
}

// The swapchain backbuffer's kind for hdr::output_encoding.
inline hdr::BackBufferKind backbuffer_kind_of(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return hdr::BackBufferKind::Float16;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return hdr::BackBufferKind::TenBit;
    default:
        return hdr::BackBufferKind::Other;
    }
}

// Log name of the color formats the stereo path meets; "other" for the rest
// (log the number next to it).
inline const char* format_name(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return "B8G8R8A8_TYPELESS";
    case DXGI_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return "B8G8R8A8_UNORM_SRGB";
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return "R8G8B8A8_TYPELESS";
    case DXGI_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return "R8G8B8A8_UNORM_SRGB";
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return "R10G10B10A2_TYPELESS";
    case DXGI_FORMAT_R10G10B10A2_UNORM: return "R10G10B10A2_UNORM";
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return "R16G16B16A16_TYPELESS";
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return "R16G16B16A16_FLOAT";
    default: return "other";
    }
}

} // namespace vrmod::flat3d
