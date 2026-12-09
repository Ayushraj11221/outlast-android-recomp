#include "shim_registry.h"

#include <cstdint>

namespace outlast::shims::media_audio {

namespace {

void stub_zero(CPUContext* ctx) noexcept { ctx->rax = 0; }
void stub_one(CPUContext* ctx) noexcept { ctx->rax = 1; }
void stub_neg_one(CPUContext* ctx) noexcept { ctx->rax = 0xFFFFFFFFFFFFFFFFULL; }

}  // namespace

void register_media_audio_shims() {
    // BINKW64.DLL (19) - video playback stubs
    static constexpr const char* kBinkZero[] = {
        "BinkPause", "BinkWait", "BinkShouldSkip", "BinkNextFrame",
        "BinkGetKeyFrame", "BinkGetRealtime", "BinkClose", "BinkGetRects",
        "BinkDoFrame", "BinkSetIOSize", "BinkSetSoundTrack", "BinkGoto",
        "BinkRegisterFrameBuffers", "BinkSetSpeakerVolumes",
        "BinkOpenXAudio2", "BinkOpen", "BinkGetError",
        "BinkGetFrameBuffersInfo", "BinkSetSoundSystem"
    };
    for (const char* s : kBinkZero) {
        register_shim("BINKW64.DLL", s, &stub_zero);
    }

    // X3DAUDIO1_7.DLL (2) & XAPOFX1_5.DLL (1)
    register_shim("X3DAUDIO1_7.DLL", "X3DAudioInitialize", &stub_zero);
    register_shim("X3DAUDIO1_7.DLL", "X3DAudioCalculate", &stub_zero);
    register_shim("XAPOFX1_5.DLL", "CreateFX", &stub_zero);

    // LIBVORBISFILE_64.DLL (7)
    register_shim("LIBVORBISFILE_64.DLL", "ov_open_callbacks", &stub_neg_one);
    register_shim("LIBVORBISFILE_64.DLL", "ov_info", &stub_zero);
    register_shim("LIBVORBISFILE_64.DLL", "ov_pcm_total", &stub_zero);
    register_shim("LIBVORBISFILE_64.DLL", "ov_time_total", &stub_zero);
    register_shim("LIBVORBISFILE_64.DLL", "ov_read", &stub_zero);
    register_shim("LIBVORBISFILE_64.DLL", "ov_pcm_seek_page", &stub_zero);
    register_shim("LIBVORBISFILE_64.DLL", "ov_clear", &stub_zero);

    (void)&stub_one;
}

}  // namespace outlast::shims::media_audio
