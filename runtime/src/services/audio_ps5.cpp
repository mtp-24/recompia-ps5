// SPDX-License-Identifier: GPL-3.0-or-later
// The PS5's audio sink (include/nxrt/audio_sink.h): the console's main output through sceAudioOut, 48 kHz 16-bit stereo.
//
// sceAudioOutOutput takes one grain (256 frames) and returns when the port can take the next, so it is the device clock: a thread of
// the sink feeds it grain by grain from a queue that write() fills, and plays silence when the queue runs dry (an underrun) rather than
// stale samples. The queue holds kQueueFrames; write() drops what does not fit, as a full XAudio2 voice does. A 6-channel stream
// (5.1, the audio services' other layout) is folded to stereo: front left and right with the centre at -3 dB; the LFE and the
// surrounds are left out. The open is Pit Stop's (its bundle's audio_start), which plays on this console.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "nxrt/audio_sink.h"
#include "nxrt/log.h"

extern "C" {
// libSceAudioOut (link stubs in the payload SDK, which ships no headers for it). Public PS4 SDK signatures.
int sceAudioOutInit(void);
int sceAudioOutOpen(int32_t user_id, int32_t type, int32_t index, uint32_t grain, uint32_t frequency, uint32_t param);
int sceAudioOutOutput(int32_t handle, const void* pcm);
int sceAudioOutClose(int32_t handle);
}

namespace nxrt::audio {
namespace {
constexpr int32_t kPortMain = 0;            // SCE_AUDIO_OUT_PORT_TYPE_MAIN
constexpr uint32_t kParamS16Stereo = 1;     // SCE_AUDIO_OUT_PARAM_FORMAT_S16_STEREO
// SCE_USER_SERVICE_USER_ID_SYSTEM: the main port belongs to the system user. The logged-in user's id is refused (0x80260011 on the
// M2a console run, 2026-11-24); Pit Stop's audio_start opens (0xFF, MAIN, 0, 256, 48000, S16_STEREO), as here.
constexpr int32_t kUserSystem = 255;
constexpr int kAlreadyInitialised = static_cast<int>(0x8026000eu);   // sceAudioOutInit's answer after the first call
constexpr uint32_t kRate = 48000;
constexpr uint32_t kGrain = 256;            // frames per sceAudioOutOutput
constexpr uint32_t kQueueFrames = 9600;     // 200 ms: room for the renderer's ~40 ms target and its bursts

class Ps5Sink final : public AudioSink {
public:
    ~Ps5Sink() override { close(); }

    bool open(uint32_t sample_rate, uint32_t channels) override {
        close();
        if (sample_rate != kRate || (channels != 2 && channels != 6)) {
            NXLOG_W("audio", "ps5 sink: %u Hz with %u channels is not supported (48000 Hz, 2 or 6 channels)", sample_rate, channels);
            return false;
        }
        static const int init_rc = sceAudioOutInit();   // once per process
        if (init_rc < 0 && init_rc != kAlreadyInitialised) {
            NXLOG_W("audio", "ps5 sink: sceAudioOutInit failed (0x%08x)", static_cast<unsigned>(init_rc));
            return false;
        }
        const int handle = sceAudioOutOpen(kUserSystem, kPortMain, 0, kGrain, kRate, kParamS16Stereo);
        if (handle < 0) {
            NXLOG_W("audio", "ps5 sink: sceAudioOutOpen failed (0x%08x)", static_cast<unsigned>(handle));
            return false;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            handle_ = handle;
            channels_ = channels;
            rate_ = sample_rate;
            ring_.assign(static_cast<size_t>(kQueueFrames) * 2, 0);
            head_ = tail_ = 0;
            stop_ = false;
            started_ = starved_ = false;
            written_ = accepted_ = dropped_ = underruns_ = errors_ = played_ = 0;
            peak_ = 0;
            low_ = UINT32_MAX;
        }
        thread_ = std::thread([this, handle] { run(handle); });
        NXLOG_I("audio", "ps5 sink: main output open (handle %d, %u-frame grains, %u channels in)", handle, kGrain, channels);
        return true;
    }

    void close() override {
        if (!thread_.joinable()) return;
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
        }
        thread_.join();   // the port returns within one grain (5.3 ms)
        int32_t handle;
        {
            std::lock_guard<std::mutex> lk(mu_);
            handle = handle_;
            handle_ = -1;
        }
        sceAudioOutClose(handle);
        NXLOG_I("audio", "%s", format_stats(name(), stats()).c_str());
    }

    uint32_t write(const int16_t* pcm, uint32_t frames) override {
        std::lock_guard<std::mutex> lk(mu_);
        written_ += frames;
        if (handle_ < 0 || !pcm) return 0;
        const uint32_t room = kQueueFrames - static_cast<uint32_t>(tail_ - head_);
        const uint32_t take = std::min(frames, room);
        for (uint32_t i = 0; i < take; ++i) {
            int16_t l = pcm[static_cast<size_t>(i) * channels_], r = pcm[static_cast<size_t>(i) * channels_ + 1];
            if (channels_ == 6) {   // FL FR C LFE SL SR: the centre at -3 dB into both sides
                const int c = pcm[static_cast<size_t>(i) * 6 + 2] * 181 / 256;
                l = static_cast<int16_t>(std::clamp(l + c, -32768, 32767));
                r = static_cast<int16_t>(std::clamp(r + c, -32768, 32767));
            }
            const size_t at = static_cast<size_t>((tail_ + i) % kQueueFrames) * 2;
            ring_[at] = l;
            ring_[at + 1] = r;
        }
        tail_ += take;
        accepted_ += take;
        dropped_ += frames - take;
        peak_ = std::max(peak_, static_cast<uint32_t>(tail_ - head_));
        started_ = true;
        return take;
    }

    uint32_t queued_frames() override {
        std::lock_guard<std::mutex> lk(mu_);
        return static_cast<uint32_t>(tail_ - head_);
    }

    bool has_device_clock() const override { return true; }
    const char* name() const override { return "ps5"; }

    SinkStats stats() override {
        std::lock_guard<std::mutex> lk(mu_);
        SinkStats s;
        s.frames_written = written_;
        s.frames_accepted = accepted_;
        s.frames_dropped = dropped_;
        s.underruns = underruns_;
        s.queued_peak_frames = peak_;
        s.queued_peak = peak_ / kGrain;
        s.queued_low_frames = low_ == UINT32_MAX ? 0 : low_;
        s.sample_rate = rate_;
        s.device_errors = errors_;
        s.frames_played = played_;
        return s;
    }

private:
    // The device thread: one grain per sceAudioOutOutput, which blocks until the port takes it. Volume and mute are applied here.
    void run(int32_t handle) {
        std::vector<int16_t> grain(kGrain * 2);
        for (;;) {
            uint32_t n = 0;   // queued frames in this grain (the rest is silence)
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (stop_) break;
                const uint32_t have = static_cast<uint32_t>(tail_ - head_);
                n = std::min(have, kGrain);
                const float vol = effective_volume();
                for (uint32_t i = 0; i < n; ++i) {
                    const size_t at = static_cast<size_t>((head_ + i) % kQueueFrames) * 2;
                    grain[i * 2] = static_cast<int16_t>(ring_[at] * vol);
                    grain[i * 2 + 1] = static_cast<int16_t>(ring_[at + 1] * vol);
                }
                std::fill(grain.begin() + n * 2, grain.end(), int16_t{0});
                head_ += n;
                if (started_) {
                    if (n < kGrain && !starved_) {
                        starved_ = true;
                        ++underruns_;
                    } else if (n == kGrain) {
                        starved_ = false;
                        low_ = std::min(low_, have - n);
                    }
                }
            }
            if (sceAudioOutOutput(handle, grain.data()) < 0) {
                // Refused: count it (the stats show it) and wait a grain's time, so a port that keeps refusing never spins a core.
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    ++errors_;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(kGrain * 1000000ull / kRate));
            } else if (n) {
                std::lock_guard<std::mutex> lk(mu_);
                played_ += n;
            }
        }
        sceAudioOutOutput(handle, nullptr);   // waits for the last grain to play out
    }

    std::mutex mu_;
    std::thread thread_;
    int32_t handle_ = -1;
    uint32_t channels_ = 2, rate_ = 0;
    std::vector<int16_t> ring_;          // kQueueFrames stereo frames
    uint64_t head_ = 0, tail_ = 0;        // frames played and frames queued, in all
    bool stop_ = false, started_ = false, starved_ = false;
    uint64_t written_ = 0, accepted_ = 0, dropped_ = 0, underruns_ = 0, errors_ = 0, played_ = 0;
    uint32_t peak_ = 0, low_ = UINT32_MAX;
};

}  // namespace

std::shared_ptr<AudioSink> make_ps5_sink() { return std::make_shared<Ps5Sink>(); }

// The console's output is the TV or the headset the system chose: there is no device to pick.
std::vector<OutputDevice> list_output_devices() { return {}; }

}  // namespace nxrt::audio
