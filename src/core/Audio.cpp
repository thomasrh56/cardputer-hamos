#include "Audio.h"
#include <cstdlib>
#include <cctype>
#include <algorithm>
#include "Config.h"
#include <M5Cardputer.h>

namespace audio {

static bool isCapturing = false;
static uint32_t captureRate = 8000;
static bool lineCapturing = false;
static int linePin = -1;
static uint32_t lineLastUs = 0;
static size_t linePos = 0;
static int lineBlockIndex = 0;
static bool lineReady = false;
static int lineReadyIndex = -1;
// The microphone and speaker buffers (8 KB) are taken when a sound app first
// needs them and given back by release() once nothing plays or records.
static int16_t (*blocks)[BLOCK] = nullptr;     // [4][BLOCK]
static int blockIndex = 0;

constexpr size_t CHUNK = 1024;
static int16_t (*chunks)[CHUNK] = nullptr;     // [3][CHUNK]: one playing, one queued, one being filled
static int chunkIndex = 0;
static Source source = nullptr;
static void* sourceUser = nullptr;
static uint32_t playRate = 8000;
static bool isPlaying = false;
static bool txFlag = false;
static std::vector<int16_t> clip;
static size_t clipPos = 0;

bool startCapture(uint32_t sampleRate) {
    if (isCapturing) stopCapture();
    if (!blocks) blocks = new int16_t[4][BLOCK];   // std::bad_alloc: the app's memory guard takes it
    std::string input = config::get("audio_input", "mic");
    for (char& c : input) c = (char)tolower((unsigned char)c);
    lineCapturing = input == "port_a";
    if (lineCapturing) {
        linePin = 1;
        std::string rig = config::get("rig_type", "");
        std::string grove = config::get("grove_io", "");
        for (char& c : rig) c = (char)tolower((unsigned char)c);
        for (char& c : grove) c = (char)tolower((unsigned char)c);
        bool serialRig = rig == "civ" || rig == "ft817" || rig == "kenwood" || rig == "yaesu";
        bool groveBusy = serialRig || grove == "key" || grove == "paddle" || grove == "wx";
        if (config::get("paddle_on", "0") == "1") {
            int dit = atoi(config::get("paddle_dit", "1").c_str());
            int dah = atoi(config::get("paddle_dah", "2").c_str());
            if (linePin == dit || linePin == dah) groveBusy = true;
        }
        if (groveBusy) {
            lineCapturing = false;
            isCapturing = false;
            M5Cardputer.Speaker.begin();
            return false;
        }
        pinMode(linePin, INPUT);
        M5Cardputer.Speaker.end();
        lineLastUs = micros();
        linePos = 0;
        lineBlockIndex = 0;
        lineReady = false;
        lineReadyIndex = -1;
        captureRate = sampleRate;
        isCapturing = true;
        return true;
    }
    M5Cardputer.Speaker.end();
    auto cfg = M5Cardputer.Mic.config();
    cfg.sample_rate = sampleRate;
    M5Cardputer.Mic.config(cfg);
    isCapturing = M5Cardputer.Mic.begin();
    captureRate = sampleRate;
    blockIndex = 0;
    if (!isCapturing) M5Cardputer.Speaker.begin();
    return isCapturing;
}

void stopCapture() {
    if (!isCapturing) return;
    if (lineCapturing) lineCapturing = false;
    else M5Cardputer.Mic.end();
    M5Cardputer.Speaker.begin();
    M5Cardputer.Speaker.setVolume((uint8_t)atoi(config::get("volume", "160").c_str()));
    isCapturing = false;
}

bool capturing() { return isCapturing; }

const int16_t* capture() {
    if (!isCapturing) return nullptr;
    if (lineCapturing) {
        uint32_t now = micros();
        uint32_t elapsed = now - lineLastUs;
        size_t due = elapsed ? (size_t)(((uint64_t)elapsed * captureRate) / 1000000u) : 0;
        if (due) {
            due = std::min(due, (size_t)4096);
            lineLastUs += (uint32_t)(((uint64_t)due * 1000000u) / captureRate);
            for (size_t i = 0; i < due; i++) {
                int raw = analogRead(linePin);
                int value = (raw - 2048) * 8;
                blocks[lineBlockIndex][linePos++] = (int16_t)std::max(-32768, std::min(32767, value));
                if (linePos >= BLOCK) {
                    lineReady = true;
                    lineReadyIndex = lineBlockIndex;
                    lineBlockIndex = (lineBlockIndex + 1) % 4;
                    linePos = 0;
                }
            }
        }
        if (lineReady) {
            lineReady = false;
            return blocks[lineReadyIndex];
        }
        return nullptr;
    }
    // The driver keeps two blocks queued: the one finished now was queued two calls ago.
    if (!M5Cardputer.Mic.record(blocks[blockIndex], BLOCK, captureRate)) return nullptr;
    const int16_t* done = blocks[(blockIndex + 2) % 4];
    blockIndex = (blockIndex + 1) % 4;
    return done;
}

void play(Source src, void* user, uint32_t sampleRate) {
    if (isCapturing) stopCapture();
    if (src && !chunks) chunks = new int16_t[3][CHUNK];
    M5Cardputer.Speaker.stop();
    source = src;
    sourceUser = user;
    playRate = sampleRate;
    isPlaying = src != nullptr;
    txFlag = false;
}

void markTransmit() { txFlag = isPlaying; }
bool transmitting() { return isPlaying && txFlag; }

void play(std::vector<int16_t>&& samples, uint32_t sampleRate) {
    clip = std::move(samples);
    clipPos = 0;
    play([](int16_t* out, size_t max, void*) -> size_t {
        size_t n = clip.size() - clipPos < max ? clip.size() - clipPos : max;
        for (size_t i = 0; i < n; i++) out[i] = clip[clipPos + i];
        clipPos += n;
        if (n == 0) std::vector<int16_t>().swap(clip);      // finished: free the memory
        return n;
    }, nullptr, sampleRate);
}

bool playing() { return isPlaying; }

void release() {
    if (isCapturing || isPlaying || M5Cardputer.Speaker.isPlaying(0)) return;
    delete[] blocks;
    blocks = nullptr;
    delete[] chunks;
    chunks = nullptr;
}

void stopPlaying() {
    source = nullptr;
    isPlaying = false;
    txFlag = false;
    M5Cardputer.Speaker.stop();
}

void tick() {
    if (!isPlaying) return;
    // Hand the speaker the next piece whenever its queue has room (it holds two).
    while (source && M5Cardputer.Speaker.isPlaying(0) < 2) {
        int16_t* buf = chunks[chunkIndex];
        size_t n = source(buf, CHUNK, sourceUser);
        if (n == 0) {
            source = nullptr;
            break;
        }
        M5Cardputer.Speaker.playRaw(buf, n, playRate, false, 1, 0);
        chunkIndex = (chunkIndex + 1) % 3;
    }
    if (!source && M5Cardputer.Speaker.isPlaying(0) == 0) {
        isPlaying = false;
        txFlag = false;
    }
}

}  // namespace audio
