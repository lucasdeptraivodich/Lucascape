#include "common/config_manager.h"
#include "common/crash_guard.h"
#include "common/win_helpers.h"
#include "engine/frame_extractor.h"
#include "engine/media_engine.h"
#include "service/service_main.h"

#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

#define KINOWALL_CHECK(expr)                                                                 \
    do {                                                                                      \
        if (!(expr)) {                                                                        \
            std::cerr << "CHECK FAILED at " << __FILE__ << ":" << __LINE__                    \
                      << ": " << #expr << "\n";                                               \
            std::exit(1);                                                                     \
        }                                                                                     \
    } while (false)

struct TempDirGuard final {
    std::filesystem::path dir;
    ~TempDirGuard() {
        if (!dir.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    }
};

void WriteMinimal2x2Bmp(const std::filesystem::path& path) {
    // 2x2 24bpp uncompressed BMP (row stride padded to 8 bytes -> 16 bytes pixel data, 54-byte header = 70 bytes total)
    static constexpr uint8_t kBmp[70] = {
        'B', 'M', 70, 0, 0, 0, 0, 0, 0, 0, 54, 0, 0, 0,
        40, 0, 0, 0, 2, 0, 0, 0, 2, 0, 0, 0, 1, 0, 24, 0,
        0, 0, 0, 0, 16, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        // Row 0 (bottom-up): blue, green + 2 pad bytes
        255, 0, 0,   0, 255, 0,   0, 0,
        // Row 1: red, white + 2 pad bytes
        0, 0, 255,   255, 255, 255,   0, 0
    };
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    KINOWALL_CHECK(out.is_open());
    out.write(reinterpret_cast<const char*>(kBmp), sizeof(kBmp));
    out.close();
}

void TestConfigRoundTripStaticAndLive() {
    using namespace velodesk;

    AppConfig cfg;
    cfg.activeId = L"static_01";
    cfg.activeVideoPath.clear();
    cfg.activeThumbPath = L"C:\\Data\\library\\static_01.jpg";
    cfg.syncedLockWallpaperId = L"static_01";
    cfg.cacheFormatVersion = kCurrentCacheFormatVersion;
    cfg.fillModeCrop = false;
    cfg.dynamicAccent = true;
    cfg.language = AppLanguage::English;

    WallpaperItem staticItem;
    staticItem.id = L"static_01";
    staticItem.name = L"Surface Studio";
    staticItem.stillImagePath = L"C:\\Walls\\surface.png";
    staticItem.thumbPath = cfg.activeThumbPath;
    staticItem.width = 5120;
    staticItem.height = 3200;
    cfg.library.push_back(staticItem);

    WallpaperItem liveItem;
    liveItem.id = L"live_02";
    liveItem.name = L"Porsche Night";
    liveItem.videoPath = L"C:\\Walls\\porsche.mp4";
    liveItem.thumbPath = L"C:\\Data\\library\\live_02.jpg";
    liveItem.width = 3840;
    liveItem.height = 2160;
    liveItem.fps = 60;
    cfg.library.push_back(liveItem);

    const std::string json = ConfigManager::Serialize(cfg);
    AppConfig parsed;
    std::wstring err;
    const bool ok = ConfigManager::Deserialize(json, parsed, &err);
    KINOWALL_CHECK(ok);
    KINOWALL_CHECK(parsed.activeId == L"static_01");
    KINOWALL_CHECK(parsed.activeVideoPath.empty());
    KINOWALL_CHECK(parsed.cacheFormatVersion == kCurrentCacheFormatVersion);
    KINOWALL_CHECK(parsed.cacheFormatVersion >= 3);
    KINOWALL_CHECK(parsed.fillModeCrop == false);
    KINOWALL_CHECK(parsed.dynamicAccent == true);
    KINOWALL_CHECK(parsed.language == AppLanguage::English);
    KINOWALL_CHECK(parsed.library.size() == 2);
    KINOWALL_CHECK(parsed.library[0].IsStaticImage());
    KINOWALL_CHECK(parsed.library[0].PrimarySourcePath() == L"C:\\Walls\\surface.png");
    KINOWALL_CHECK(!parsed.library[1].IsStaticImage());
    KINOWALL_CHECK(parsed.library[1].fps == 60);
}

void TestServiceBinaryPathMatching() {
    using velodesk::IsServiceBinaryPathMatching;

    const std::wstring current = L"C:\\Users\\LucasTUF\\Projects\\KinoWall\\dist\\KinoWall.exe";
    KINOWALL_CHECK(IsServiceBinaryPathMatching(
        L"\"C:\\Users\\LucasTUF\\Projects\\KinoWall\\dist\\KinoWall.exe\" --service", current));
    KINOWALL_CHECK(IsServiceBinaryPathMatching(
        L"  \"c:/users/lucastuf/projects/kinowall/dist/kinowall.exe\"  --service  ", current));
    KINOWALL_CHECK(IsServiceBinaryPathMatching(
        L"C:\\Users\\LucasTUF\\Projects\\KinoWall\\dist\\KinoWall.exe --service", current));

    // Moved / legacy folder must NOT match
    KINOWALL_CHECK(!IsServiceBinaryPathMatching(
        L"\"C:\\Users\\LucasTUF\\Projects\\Lucascape\\dist\\KinoWall.exe\" --service", current));
    // Wrong or missing flag must NOT match
    KINOWALL_CHECK(!IsServiceBinaryPathMatching(
        L"\"C:\\Users\\LucasTUF\\Projects\\KinoWall\\dist\\KinoWall.exe\" --autostart", current));
    KINOWALL_CHECK(!IsServiceBinaryPathMatching(
        L"\"C:\\Users\\LucasTUF\\Projects\\KinoWall\\dist\\KinoWall.exe\"", current));
    KINOWALL_CHECK(!IsServiceBinaryPathMatching(
        L"\"C:\\Users\\LucasTUF\\Projects\\KinoWall\\dist\\KinoWall.exe --service", current));
}

void TestStaticWallpaperPreviewOverwritesStaleCache() {
    velodesk::ComInitializer comInit(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    KINOWALL_CHECK(static_cast<bool>(comInit));

    TempDirGuard tmp;
    tmp.dir = std::filesystem::temp_directory_path() /
              (L"KinoWallTests_" + std::to_wstring(::GetCurrentProcessId()));
    std::filesystem::create_directories(tmp.dir);

    const std::filesystem::path stillPath = tmp.dir / L"static_wall.bmp";
    const std::filesystem::path cachePath = tmp.dir / L"cached_first_frame.jpg";
    WriteMinimal2x2Bmp(stillPath);

    // Seed stale cache simulating previous live wallpaper's first frame
    {
        std::ofstream stale(cachePath, std::ios::binary | std::ios::trunc);
        KINOWALL_CHECK(stale.is_open());
        stale << "STALE_LIVE_FRAME";
    }

    // Missing still image with empty videoPath must preserve still error (not "Video file not found")
    std::wstring missingErr;
    const bool missingOk = velodesk::ExtractWallpaperPreviewToJpeg(
        (tmp.dir / L"does_not_exist.png").wstring(), L"", cachePath.wstring(), 3840, 0.92f, &missingErr);
    KINOWALL_CHECK(!missingOk);
    KINOWALL_CHECK(missingErr.find(L"Still image not found") != std::wstring::npos);

    // Valid still image with empty videoPath via PrepareWallpaperCacheFile must overwrite stale cache
    std::wstring targetPath;
    bool regenerated = false;
    std::wstring okErr;
    const bool prepOk = velodesk::PrepareWallpaperCacheFile(
        stillPath.wstring(), L"", L"", cachePath.wstring(), /*regenerateCache=*/true, 3840, targetPath, regenerated, &okErr);
    KINOWALL_CHECK(prepOk);
    KINOWALL_CHECK(regenerated);
    KINOWALL_CHECK(::_wcsicmp(targetPath.c_str(), cachePath.c_str()) == 0);

    std::ifstream in(cachePath, std::ios::binary);
    KINOWALL_CHECK(in.is_open());
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    KINOWALL_CHECK(bytes.size() > 32);
    KINOWALL_CHECK(bytes[0] == 0xFF && bytes[1] == 0xD8);
}

[[nodiscard]] bool WriteMinimalMp4WithAudio(const std::filesystem::path& path) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IMFSinkWriter> writer;
    HRESULT hr = ::MFCreateSinkWriterFromURL(path.c_str(), nullptr, nullptr, &writer);
    if (FAILED(hr) || !writer) {
        return false;
    }

    constexpr UINT32 kW = 64;
    constexpr UINT32 kH = 64;
    constexpr UINT32 kFps = 30;
    constexpr LONGLONG kFrameDur = 10000000LL / kFps;

    ComPtr<IMFMediaType> vidOut;
    ::MFCreateMediaType(&vidOut);
    vidOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    vidOut->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    vidOut->SetUINT32(MF_MT_AVG_BITRATE, 400000);
    vidOut->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    ::MFSetAttributeSize(vidOut.Get(), MF_MT_FRAME_SIZE, kW, kH);
    ::MFSetAttributeRatio(vidOut.Get(), MF_MT_FRAME_RATE, kFps, 1);
    ::MFSetAttributeRatio(vidOut.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    DWORD vidStream = 0;
    if (FAILED(writer->AddStream(vidOut.Get(), &vidStream))) {
        return false;
    }

    ComPtr<IMFMediaType> vidIn;
    ::MFCreateMediaType(&vidIn);
    vidIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    vidIn->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    vidIn->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    ::MFSetAttributeSize(vidIn.Get(), MF_MT_FRAME_SIZE, kW, kH);
    ::MFSetAttributeRatio(vidIn.Get(), MF_MT_FRAME_RATE, kFps, 1);
    ::MFSetAttributeRatio(vidIn.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (FAILED(writer->SetInputMediaType(vidStream, vidIn.Get(), nullptr))) {
        return false;
    }

    // Include an AAC audio track so the test verifies audio streams are never opened by WASAPI.
    ComPtr<IMFMediaType> audOut;
    ::MFCreateMediaType(&audOut);
    audOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    audOut->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
    audOut->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    audOut->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
    audOut->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
    audOut->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 12000);
    DWORD audStream = 0;
    bool hasAudio = SUCCEEDED(writer->AddStream(audOut.Get(), &audStream));
    if (hasAudio) {
        ComPtr<IMFMediaType> audIn;
        ::MFCreateMediaType(&audIn);
        audIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        audIn->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        audIn->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        audIn->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
        audIn->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        audIn->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
        audIn->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 48000 * 4);
        if (FAILED(writer->SetInputMediaType(audStream, audIn.Get(), nullptr))) {
            return false;
        }
    }

    if (FAILED(writer->BeginWriting())) {
        return false;
    }

    for (LONGLONG f = 0; f < 5; ++f) {
        ComPtr<IMFMediaBuffer> vbuf;
        const DWORD vbytes = kW * kH * 4;
        if (FAILED(::MFCreateMemoryBuffer(vbytes, &vbuf))) {
            return false;
        }
        BYTE* ptr = nullptr;
        if (SUCCEEDED(vbuf->Lock(&ptr, nullptr, nullptr))) {
            std::memset(ptr, static_cast<int>((f * 40) & 0xFF), vbytes);
            vbuf->Unlock();
            vbuf->SetCurrentLength(vbytes);
        }
        ComPtr<IMFSample> vsamp;
        ::MFCreateSample(&vsamp);
        vsamp->AddBuffer(vbuf.Get());
        vsamp->SetSampleTime(f * kFrameDur);
        vsamp->SetSampleDuration(kFrameDur);
        if (FAILED(writer->WriteSample(vidStream, vsamp.Get()))) {
            return false;
        }
    }

    if (hasAudio) {
        ComPtr<IMFMediaBuffer> abuf;
        const DWORD abytes = 48000 * 4 / 5;
        if (SUCCEEDED(::MFCreateMemoryBuffer(abytes, &abuf))) {
            BYTE* ptr = nullptr;
            if (SUCCEEDED(abuf->Lock(&ptr, nullptr, nullptr))) {
                std::memset(ptr, 0, abytes);
                abuf->Unlock();
                abuf->SetCurrentLength(abytes);
            }
            ComPtr<IMFSample> asamp;
            ::MFCreateSample(&asamp);
            asamp->AddBuffer(abuf.Get());
            asamp->SetSampleTime(0);
            asamp->SetSampleDuration(2000000LL);
            static_cast<void>(writer->WriteSample(audStream, asamp.Get()));
        }
    }

    return SUCCEEDED(writer->Finalize());
}

[[nodiscard]] int CountAudioSessionsForCurrentProcess() {
    using Microsoft::WRL::ComPtr;
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(::CoCreateInstance(
            __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
        return 0;
    }
    ComPtr<IMMDevice> dev;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &dev)) || !dev) {
        return 0;
    }
    ComPtr<IAudioSessionManager2> mgr;
    if (FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                             reinterpret_cast<void**>(mgr.GetAddressOf()))) || !mgr) {
        return 0;
    }
    ComPtr<IAudioSessionEnumerator> sesEnum;
    if (FAILED(mgr->GetSessionEnumerator(&sesEnum)) || !sesEnum) {
        return 0;
    }
    int count = 0;
    sesEnum->GetCount(&count);
    const DWORD selfPid = ::GetCurrentProcessId();
    int owned = 0;
    for (int i = 0; i < count; ++i) {
        ComPtr<IAudioSessionControl> ctl;
        ComPtr<IAudioSessionControl2> ctl2;
        if (SUCCEEDED(sesEnum->GetSession(i, &ctl)) && ctl && SUCCEEDED(ctl.As(&ctl2)) && ctl2) {
            DWORD pid = 0;
            if (SUCCEEDED(ctl2->GetProcessId(&pid)) && pid == selfPid) {
                ++owned;
            }
        }
    }
    return owned;
}

void TestVideoPlaybackCreatesZeroAudioSessions() {
    velodesk::ComInitializer comInit(COINIT_MULTITHREADED);
    KINOWALL_CHECK(static_cast<bool>(comInit));
    KINOWALL_CHECK(SUCCEEDED(::MFStartup(MF_VERSION, MFSTARTUP_LITE)));

    const auto tempRoot = std::filesystem::temp_directory_path() / L"kinowall_test_audio";
    std::filesystem::create_directories(tempRoot);
    TempDirGuard cleanup{tempRoot};
    const auto mp4Path = tempRoot / L"sample_with_audio.mp4";
    KINOWALL_CHECK(WriteMinimalMp4WithAudio(mp4Path));

    {
        velodesk::MediaEnginePlayer player;
        std::wstring err;
        KINOWALL_CHECK(player.Initialize(&err));
        KINOWALL_CHECK(player.LoadSource(mp4Path.wstring(), /*fillModeCrop=*/true, /*startPlaying=*/true, &err));
        KINOWALL_CHECK(player.IsReady());
        KINOWALL_CHECK(!player.HasError());
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        KINOWALL_CHECK(CountAudioSessionsForCurrentProcess() == 0);
        player.Shutdown();
    }

    ::MFShutdown();
}

void TestFindMatchingLibraryItemOverwrite() {
    std::vector<velodesk::WallpaperItem> lib;

    velodesk::WallpaperItem livePorsche;
    livePorsche.id = velodesk::ConfigManager::MakeWallpaperId(L"C:\\Users\\Demo\\Videos\\Porsche.mp4");
    livePorsche.name = L"Porsche";
    livePorsche.videoPath = L"C:\\Users\\Demo\\Videos\\Porsche.mp4";
    livePorsche.thumbPath = L"C:\\Data\\lib\\porsche.jpg";
    lib.push_back(livePorsche);

    velodesk::WallpaperItem staticRose;
    staticRose.id = velodesk::ConfigManager::MakeWallpaperId(L"C:\\Users\\Demo\\Pictures\\rose.jpg");
    staticRose.name = L"rose";
    staticRose.stillImagePath = L"C:\\Users\\Demo\\Pictures\\rose.jpg";
    staticRose.thumbPath = L"C:\\Data\\lib\\rose.jpg";
    lib.push_back(staticRose);

    velodesk::WallpaperItem dashVideo;
    dashVideo.id = L"aaaa111122223333_drift";
    dashVideo.name = L"drift";
    dashVideo.videoPath = L"C:\\Users\\Demo\\AppData\\Local\\KinoWall\\media\\aaaa111122223333_drift.mp4";
    lib.push_back(dashVideo);

    // Same exact path (case-insensitive) -> matches index 0.
    velodesk::WallpaperItem exactSame = livePorsche;
    exactSame.id = velodesk::ConfigManager::MakeWallpaperId(L"c:\\users\\demo\\videos\\porsche.mp4");
    KINOWALL_CHECK(velodesk::ConfigManager::FindMatchingLibraryItemIndex(lib, exactSame) == 0);

    // Same filename from a different folder -> overwrites existing index 1.
    velodesk::WallpaperItem movedRose;
    movedRose.id = velodesk::ConfigManager::MakeWallpaperId(L"D:\\Downloads\\ROSE.JPG");
    movedRose.name = L"ROSE";
    movedRose.stillImagePath = L"D:\\Downloads\\ROSE.JPG";
    KINOWALL_CHECK(velodesk::ConfigManager::FindMatchingLibraryItemIndex(lib, movedRose) == 1);

    // Fragmented DASH MP4 re-added from disk matches original item.name + .mp4 -> index 2.
    velodesk::WallpaperItem readdedDash;
    readdedDash.id = velodesk::ConfigManager::MakeWallpaperId(L"E:\\Temp\\drift.mp4");
    readdedDash.name = L"drift";
    readdedDash.videoPath = L"E:\\Temp\\drift.mp4";
    KINOWALL_CHECK(velodesk::ConfigManager::FindMatchingLibraryItemIndex(lib, readdedDash) == 2);

    // Same stem but opposite category (still Porsche.jpg vs video Porsche.mp4) must NOT overwrite.
    velodesk::WallpaperItem stillPorsche;
    stillPorsche.id = velodesk::ConfigManager::MakeWallpaperId(L"D:\\Pictures\\Porsche.jpg");
    stillPorsche.name = L"Porsche";
    stillPorsche.stillImagePath = L"D:\\Pictures\\Porsche.jpg";
    KINOWALL_CHECK(velodesk::ConfigManager::FindMatchingLibraryItemIndex(lib, stillPorsche) == lib.size());
}

void TestCrashGuardSehAndDiagnosticLog() {
    DWORD code = 0;
    int ran = 0;
    const bool normalOk = velodesk::RunWithSehGuard([&]() noexcept {
        ran = 42;
    }, &code);
    KINOWALL_CHECK(normalOk);
    KINOWALL_CHECK(code == 0);
    KINOWALL_CHECK(ran == 42);

    DWORD faultCode = 0;
    const bool faultOk = velodesk::RunWithSehGuard([&]() noexcept {
        ::RaiseException(0xC0000005UL, 0, 0, nullptr);
    }, &faultCode);
    KINOWALL_CHECK(!faultOk);
    KINOWALL_CHECK(faultCode == 0xC0000005UL);

    const auto tempRoot = std::filesystem::temp_directory_path() / L"kinowall_test_crashguard";
    std::filesystem::create_directories(tempRoot);
    TempDirGuard cleanup{tempRoot};
    const auto logPath = tempRoot / L"crash.log";

    KINOWALL_CHECK(velodesk::WriteCrashDiagnosticToPath(
        logPath, L"TEST_FAULT", L"Simulated decoder SEH exception", faultCode, nullptr));

    std::ifstream in(logPath, std::ios::binary);
    KINOWALL_CHECK(in.is_open());
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    KINOWALL_CHECK(content.find("TEST_FAULT") != std::string::npos);
    KINOWALL_CHECK(content.find("0xC0000005") != std::string::npos);
    KINOWALL_CHECK(content.find("Simulated decoder SEH exception") != std::string::npos);
}

}  // namespace

int main() {
    TestConfigRoundTripStaticAndLive();
    TestServiceBinaryPathMatching();
    TestStaticWallpaperPreviewOverwritesStaleCache();
    TestVideoPlaybackCreatesZeroAudioSessions();
    TestFindMatchingLibraryItemOverwrite();
    TestCrashGuardSehAndDiagnosticLog();
    std::cout << "All KinoWall tests passed.\n";
    return 0;
}
