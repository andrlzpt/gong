//go:build android && cgo

#include <android/log.h>
#include <oboe/Oboe.h>
#include <memory>
#include <cmath>
#include <atomic>
#include <algorithm>
#include <vector>
#include <time.h>
#include <array>
#include <utility>

static int64_t monotonicNanos() {
    timespec now{};

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return 0;
    }

    return static_cast<int64_t>(now.tv_sec) * 1000000000LL + now.tv_nsec;
}

class ToneCallback : public oboe::AudioStreamDataCallback {
private:
    static constexpr double twoPi = 6.283185307179586;
    static constexpr double frequency = 1000.0;
    static constexpr float amplitude = 0.03f;
    
    double phase = 0.0;
    int32_t frameInCycle = 0;

    struct PulseMarker {
        int64_t framePosition;
        int32_t offsetInBlock;
        int64_t callbackNanos;
    };

    std::array<PulseMarker, 64> pulseMarkers{};
    size_t pulseMarkerCount = 0;
    int64_t renderedFrames = 0;

public:
    std::atomic<uint32_t> calls{0};

    std::atomic<int64_t> firstCallbackNanos{0};

    // Call somente após ter fechado o output stream com sucesso
    void logPulseMarkers() const {
        for (size_t i = 0; i < pulseMarkerCount; ++i) {
            const auto& marker = pulseMarkers[i];

            __android_log_print(
                ANDROID_LOG_INFO, "GONG",
                "Output pulse: frame=%lld, blockOffset=%d, callback=%lld ns",
                static_cast<long long>(marker.framePosition),
                static_cast<int>(marker.offsetInBlock),
                static_cast<long long>(marker.callbackNanos)
            );
        }
    }

    // Call somente após ter fechado o output stream com sucesso
    void logObservedDelay(int64_t inputNanos) const {
        const PulseMarker* nearest = nullptr;

        for(size_t i = 0; i < pulseMarkerCount; ++i) {
            const auto& marker = pulseMarkers[i];

            if (marker.callbackNanos <= 0 || marker.callbackNanos > inputNanos) {
                continue;
            }

            if (nearest == nullptr || marker.callbackNanos > nearest->callbackNanos) {
                nearest = &marker;
            }
        }

        if (nearest == nullptr || inputNanos - nearest->callbackNanos > 250000000LL) {
            __android_log_print(
                ANDROID_LOG_WARN, "GONG",
                "Observed delay: no matching output pulse within 250 ms"
            );
            return;
        }

        const double delayMs = (inputNanos - nearest->callbackNanos) / 1000000.0;

        __android_log_print(
            ANDROID_LOG_INFO, "GONG",
            "Observed callback delay: %.2f ms; outputFrame=%lld",
            delayMs,
            static_cast<long long>(nearest->framePosition)
        );
    }

    oboe::DataCallbackResult onAudioReady(
            oboe::AudioStream* stream,
            void* audioData,
            int32_t numFrames) override {
        
        const int64_t blockNanos = monotonicNanos();

        if (calls.load(std::memory_order_relaxed) == 0) {
            firstCallbackNanos.store(blockNanos, std::memory_order_release);
        }
        
        auto* samples = static_cast<float*>(audioData);

        const double phaseStep = twoPi * frequency / stream->getSampleRate();

        const int32_t channels = stream->getChannelCount();

        const int32_t sampleRate = stream->getSampleRate();
        const int32_t pulseStart = sampleRate / 5;
        const int32_t pulseFrames = sampleRate / 20;

        for (int32_t frame = 0; frame < numFrames; ++frame) {
            float sample = 0.0f;

            const int32_t pulseFrame = frameInCycle - pulseStart;

            if (pulseFrame == 0 && pulseMarkerCount < pulseMarkers.size()) {
                pulseMarkers[pulseMarkerCount++] = {
                    renderedFrames + frame,
                    frame,
                    blockNanos
                };
            }

            if (pulseFrame >= 0 && pulseFrame < pulseFrames) {
                const double position =
                        static_cast<double>(pulseFrame) / (pulseFrames - 1);

                const double envelope =
                        0.5 * (1.0 - std::cos(twoPi * position));

                sample = amplitude
                        * static_cast<float>(envelope * std::sin(phase));
            }

            for (int32_t channel = 0; channel < channels; ++channel) {
                samples[frame * channels + channel] = sample;
            }

            phase += phaseStep;
            if (phase >= twoPi) {
                phase -= twoPi;
            }

            frameInCycle++;
            if (frameInCycle >= sampleRate) {
                frameInCycle = 0;
            }

        }

        renderedFrames += numFrames;

        calls.fetch_add(1, std::memory_order_relaxed);

        return oboe::DataCallbackResult::Continue;
    }
};

class InputCallback : public oboe::AudioStreamDataCallback {
private:
    std::vector<float> captured;
    struct InputBlock {
        uint32_t firstSample;
        uint32_t sampleCount;
        int64_t callbackNanos;
    };

    std::array<InputBlock, 4096> inputBlocks{};
    size_t inputBlockCount = 0;

public:
    std::atomic<float> peak{0.0f};
    std::atomic<uint32_t> calls{0};
    std::atomic<uint32_t> capturedSamples{0};
    std::atomic<int64_t> firstCallbackNanos{0};

    void prepareCapture(int32_t sampleRate, int32_t channels) {
        const size_t sampleCount = static_cast<size_t>(sampleRate) * channels * 3;
        captured.assign(sampleCount, 0.0f);
        capturedSamples.store(0, std::memory_order_relaxed);
    }

    // Call somente após ter fechado o input stream com sucesso.
    void logCaptureStats() const {
        const uint32_t count = capturedSamples.load(std::memory_order_acquire);

        if (count == 0) {
            __android_log_print(
                ANDROID_LOG_INFO, "GONG",
                "Capture stats: no samples"
            );

            return;
        }

        double sumSquares = 0.0;
        float capturePeak = 0.0f;

        for (uint32_t i = 0; i < count; ++i) {
            const float sample = captured[i];
            capturePeak = std::max(capturePeak, std::fabs(sample));
            sumSquares += static_cast<double>(sample) * sample;
        }

        const double rms = std::sqrt(sumSquares / count);
        const double peakDb = 20.0 * std::log10(std::max<double>(capturePeak, 0.000001));
        const double rmsDb = 20.0 * std::log10(std::max(rms, 0.000001));

        __android_log_print(
            ANDROID_LOG_INFO, "GONG",
            "Capture stats: peak=%.6f (%.2f dBFS), RMS=%.6f (%.2f dBFS)",
            static_cast<double>(capturePeak), peakDb,
            rms, rmsDb  
        );
    }

    // Call somente após ter fechado o input stream com sucesso
    void logCandidateBlock(uint32_t sampleIndex, const ToneCallback* reference = nullptr) const {
        for (size_t i = 0; i < inputBlockCount; ++i) {
            const auto& block = inputBlocks[i];

            if (sampleIndex >= block.firstSample && 
                sampleIndex - block.firstSample < block.sampleCount) {
                __android_log_print(
                    ANDROID_LOG_INFO, "GONG",
                    "Input candidate block: firstSample=%u, count=%u, "
                    "offset=%u, callback=%lld ns",
                    static_cast<unsigned int>(block.firstSample),
                    static_cast<unsigned int>(block.sampleCount),
                    static_cast<unsigned int>(sampleIndex - block.firstSample),
                    static_cast<long long>(block.callbackNanos)
                );

                if (reference != nullptr && block.callbackNanos > 0) {
                    reference->logObservedDelay(block.callbackNanos);
                }
                return;
            }
        }

        __android_log_print(
            ANDROID_LOG_WARN, "GONG",
            "Input candidate block unavailable: sample=%u",
            static_cast<unsigned int>(sampleIndex)
        );
    }

    // Call somente após ter fechado o input stream com sucesso.
    void logToneCandidates(int32_t sampleRate, int32_t channels, const ToneCallback* reference = nullptr) const {
        if (sampleRate < 100 || channels != 1) {
            __android_log_print(
                ANDROID_LOG_WARN, "GONG",
                "Tone detection requires mono input and a valid sample rate"
            );
            return;
        }

        const uint32_t count = capturedSamples.load(std::memory_order_acquire);
        const uint32_t window = sampleRate / 100;
        const double twoPi = 6.283185307179586;
        const double step = twoPi * 1000.0 / sampleRate;

        int64_t lastCandidate = -static_cast<int64_t>(sampleRate);
        int candidates = 0;

        for (uint32_t start = 0; start + window <= count; start += window) {
            double real = 0.0;
            double imaginary = 0.0;
            double energy = 0.0;

            for (uint32_t i = 0; i < window; i++) {
                const double sample = captured[start + i];
                real += sample * std::cos(step * i);
                imaginary += sample * std::sin(step * i);
                energy += sample * sample;
            }

            const double rms = std::sqrt(energy / window);
            const double score = energy > 0.0 
                ? 2.0 * (real * real + imaginary * imaginary) / (window * energy)
                : 0.0;
            const bool separated = static_cast<int64_t>(start) - lastCandidate >= sampleRate / 4;

            if (rms > 0.0001 && score > 0.6 && separated) {
                __android_log_print(
                    ANDROID_LOG_INFO, "GONG",
                    "Tone candidate: %.1f ms into capture, score=%.2f",
                    1000.0 * start / sampleRate, score
                );

                logCandidateBlock(start, reference);

                lastCandidate = start;
                candidates++;
            }

        }
        __android_log_print(
            ANDROID_LOG_INFO, "GONG",
            "Tone candidates: %d", candidates
        );
    }

    // Call uma vez, após fechar o stream e terminar os diagnósticos
    std::vector<float> releaseCapture() {
        const uint32_t count = capturedSamples.load(std::memory_order_acquire);

        captured.resize(count);
        return std::move(captured);
    }

    oboe::DataCallbackResult onAudioReady(
            oboe::AudioStream* stream,
            void* audioData,
            int32_t numFrames) override {
        
        const int64_t blockNanos = monotonicNanos();
        
        if (calls.load(std::memory_order_relaxed) == 0) {
            firstCallbackNanos.store(blockNanos, std::memory_order_release);
        }

        const auto* samples = static_cast<const float*>(audioData);
        const int32_t sampleCount = numFrames *stream->getChannelCount();

        const size_t offset = capturedSamples.load(std::memory_order_relaxed);
        const size_t remaining = captured.size() - offset;
        const size_t toCopy = std::min(remaining, static_cast<size_t>(sampleCount));

        if (toCopy > 0) {

            if (inputBlockCount < inputBlocks.size()) {
                inputBlocks[inputBlockCount++] = {
                    static_cast<uint32_t>(offset),
                    static_cast<uint32_t>(toCopy),
                    blockNanos
                };
            }

            std::copy_n(samples, toCopy, captured.data() + offset);

            capturedSamples.store(
                static_cast<uint32_t>(offset + toCopy),
                std::memory_order_release
            );
        }

        float blockPeak = 0.0f;

        for (int32_t i = 0; i < sampleCount; ++i) {
            const float magnitude = std::fabs(samples[i]);
            if (magnitude > blockPeak) {
                blockPeak = magnitude;
            }
        }

        float previous = peak.load(std::memory_order_relaxed);

        while (blockPeak > previous &&
                !peak.compare_exchange_weak(
                    previous, blockPeak, std::memory_order_relaxed
                )
            ) {
        }

        calls.fetch_add(1, std::memory_order_relaxed);

        return oboe::DataCallbackResult::Continue;
    }
};

static_assert(std::atomic<uint32_t>::is_always_lock_free);

static_assert(std::atomic<float>::is_always_lock_free);

static_assert(std::atomic<int64_t>::is_always_lock_free);

struct RecordedTake {
    std::vector<float>samples;
    int32_t sampleRate = 0;
    int32_t channels = 0;
};

class TakePlaybackCallback : public oboe::AudioStreamDataCallback {
private:
    const std::vector<float> samples;
    size_t position = 0;

public:
    std::atomic<bool> finished{false};

    explicit TakePlaybackCallback(const RecordedTake& take) 
        : samples(take.samples) {
    }

    oboe::DataCallbackResult onAudioReady(
            oboe::AudioStream* stream,
            void* audioData,
            int32_t numFrames) override {

        auto* output = static_cast<float*>(audioData);

        const size_t requested = static_cast<size_t>(numFrames) * stream->getChannelCount();

        std::fill_n(output, requested, 0.0f);

        const size_t remaining = samples.size() - position;
        const size_t toCopy = std::min(requested, remaining);

        if (toCopy > 0) {
            std::copy_n(samples.data() + position, toCopy, output);
            position += toCopy;
        }

        if(position == samples.size()) {
            finished.store(true, std::memory_order_release);
        }

        return oboe::DataCallbackResult::Continue;
    }

};

class AudioEngine {
public:
    int start();
    int stop();
    int startInput();
    int stopInput();
    float readInputPeak();
    int playTake();

private:
    std::shared_ptr<ToneCallback> callback;
    std::shared_ptr<oboe::AudioStream> stream;
    std::shared_ptr<InputCallback> inputCallback;
    std::shared_ptr<oboe::AudioStream> inputStream;
    std::shared_ptr<ToneCallback> inputReference;
    std::shared_ptr<TakePlaybackCallback> playbackCallback;
    std::shared_ptr<oboe::AudioStream> playbackStream;

    RecordedTake take;
};

static AudioEngine engine;

static void logBuffers(const char* name, oboe::AudioStream* audioStream) {
    const int32_t rate = audioStream->getSampleRate();
    const int32_t burst = audioStream->getFramesPerBurst();
    const int32_t size = audioStream->getBufferSizeInFrames();
    const int32_t capacity = audioStream->getBufferCapacityInFrames();

    __android_log_print(
        ANDROID_LOG_INFO, "GONG",
        "%s buffers: burst=%d, size=%d, capacity=%d frames",
        name,
        static_cast<int>(burst),
        static_cast<int>(size),
        static_cast<int>(capacity)
    );

    if (rate > 0 && size > 0) {
        __android_log_print(
            ANDROID_LOG_INFO, "GONG",
            "%s buffer duration: %.2f ms",
            name, 1000.0 * size / rate
        );
    }
}

int AudioEngine::start() {
    if (stream != nullptr) {
        return 0;
    }
    __android_log_print(
        ANDROID_LOG_INFO,
        "GONG",
        "Go -> C++ -> Oboe: %s",
        oboe::getVersionText()
    );

    callback = std::make_shared<ToneCallback>();

    oboe::AudioStreamBuilder builder;
    builder.setDirection(oboe::Direction::Output);
    builder.setPerformanceMode(oboe::PerformanceMode::LowLatency);
    builder.setSharingMode(oboe::SharingMode::Exclusive);
    builder.setFormat(oboe::AudioFormat::Float);
    builder.setChannelCount(oboe::ChannelCount::Mono);

    builder.setDataCallback(callback);

    oboe::Result result = builder.openStream(stream);

    if (result != oboe::Result::OK) {
        __android_log_print(
            ANDROID_LOG_ERROR, "GONG",
            "Open output failed: %s", oboe::convertToText(result)
        );
        stream.reset();
        callback.reset();

        return -1;
    }

    __android_log_print(
        ANDROID_LOG_INFO, "GONG",
        "Output opened: API=%s, rate=%d, channels=%d, mode=%s, sharing=%s",
        oboe::convertToText(stream->getAudioApi()),
        stream->getSampleRate(),
        stream->getChannelCount(),
        oboe::convertToText(stream->getPerformanceMode()),
        oboe::convertToText(stream->getSharingMode())
    );

    result = stream->requestStart();

    if (result != oboe::Result::OK) {
        __android_log_print(
            ANDROID_LOG_ERROR, "GONG",
            "Start output failed: %s", oboe::convertToText(result)
        );
        stream->close();
        stream.reset();
        callback.reset();
        return -1;
    }

    logBuffers("Output", stream.get());

    return 0;
}

static void logXRuns(const char* name, oboe::AudioStream* audioStream) {
    const auto result = audioStream->getXRunCount();

    if (result) {
        __android_log_print(
            ANDROID_LOG_INFO, "GONG",
            "%s xruns: %d",
            name, static_cast<int>(result.value())
        );
    } else {
        __android_log_print(
            ANDROID_LOG_WARN, "GONG",
            "%s xrun count unavailable: %s",
            name, oboe::convertToText(result.error())
        );
    }
}

static void logLatency(const char* name, oboe::AudioStream* audioStream) {
    __android_log_print(
        ANDROID_LOG_INFO, "GONG",
        "%s MMAP: %s",
        name,
        oboe::OboeExtensions::isMMapUsed(audioStream) ? "yes" : "no"
    );

    __android_log_print(
        ANDROID_LOG_INFO, "GONG",
        "%s latency query: API=%s, state=%s",
        name,
        oboe::convertToText(audioStream->getAudioApi()),
        oboe::convertToText(audioStream->getState())
    );
    const auto result = audioStream->calculateLatencyMillis();

    if (result) {
        __android_log_print(
            ANDROID_LOG_INFO, "GONG",
            "%s estimated latency: %.2f ms",
            name, result.value()
        );
    } else {
        __android_log_print(
            ANDROID_LOG_WARN, "GONG",
            "%s latency unavailable: %s",
            name, oboe::convertToText(result.error())
        );
    }
}

int AudioEngine::stop() {
    if (playbackStream != nullptr) {
        const oboe::Result result = playbackStream->close();

        __android_log_print(
            ANDROID_LOG_INFO, "GONG",
            "Take playback close: %s", oboe::convertToText(result)
        );

        if (result != oboe::Result::OK) {
            return -1;
        }

        playbackStream.reset();
        playbackCallback.reset();
    }


    if (stream == nullptr) {
        return 0;
    }

    logLatency("Output", stream.get());

    logXRuns("Output", stream.get());

    const oboe::Result result = stream->close();

    __android_log_print(
        ANDROID_LOG_INFO, "GONG",
        "Output close: %s", oboe::convertToText(result)
    );

    __android_log_print(
        ANDROID_LOG_INFO, "GONG",
        "Output callbacks: %u",
        static_cast<unsigned int>(
            callback->calls.load(std::memory_order_relaxed))
    );

    if (result != oboe::Result::OK) {
        return -1;
    }

    __android_log_print(
        ANDROID_LOG_INFO, "GONG",
        "Output first callback: %lld ns",
        static_cast<long long>(
            callback->firstCallbackNanos.load(std::memory_order_acquire)
        )
    );

    callback->logPulseMarkers();

    stream.reset();
    callback.reset();
    return 0;
}

int AudioEngine::playTake() {
    if (inputStream != nullptr ||
        take.samples.empty() ||
        take.sampleRate <= 0 ||
        take.channels <= 0) {
        __android_log_print(
            ANDROID_LOG_ERROR, "GONG",
            "Cannot play take: stop recording and retain a valid take first"
        );
        return -1;
    }

    if (stop() != 0) {
        return -1;
    }

    playbackCallback = std::make_shared<TakePlaybackCallback>(take);

    oboe::AudioStreamBuilder builder;
    builder.setDirection(oboe::Direction::Output);
    builder.setPerformanceMode(oboe::PerformanceMode::LowLatency);
    builder.setSharingMode(oboe::SharingMode::Exclusive);
    builder.setFormat(oboe::AudioFormat::Float);
    builder.setSampleRate(take.sampleRate);
    builder.setChannelCount(take.channels);
    builder.setDataCallback(playbackCallback);

    oboe::Result result = builder.openStream(playbackStream);

    if (result != oboe::Result::OK) {
        __android_log_print(
            ANDROID_LOG_ERROR, "GONG",
            "Open take playback failed: %s", oboe::convertToText(result)
        );
        playbackStream.reset();
        playbackCallback.reset();
        return -1;
    }

    if (playbackStream->getSampleRate() != take.sampleRate ||
        playbackStream->getChannelCount() != take.channels ||
        playbackStream->getFormat() != oboe::AudioFormat::Float) {
        __android_log_print(
            ANDROID_LOG_ERROR, "GONG",
            "Take playback format mismatch"
        );
        stop();
        return -1;
    }

    result = playbackStream->requestStart();

    if (result != oboe::Result::OK) {
        __android_log_print(
            ANDROID_LOG_ERROR, "GONG",
            "Start take playback failed: %s", oboe::convertToText(result)
        );
        stop();
        return -1;
    }

    __android_log_print(
        ANDROID_LOG_INFO, "GONG",
        "Take playback started"
    );
    return 0;

}

int AudioEngine::startInput() {
    if (inputStream != nullptr) {
        return 0;
    }

    inputCallback = std::make_shared<InputCallback>();

    oboe::AudioStreamBuilder builder;
    builder.setDirection(oboe::Direction::Input);
    builder.setPerformanceMode(oboe::PerformanceMode::LowLatency);
    builder.setSharingMode(oboe::SharingMode::Exclusive);
    builder.setFormat(oboe::AudioFormat::Float);
    builder.setChannelCount(oboe::ChannelCount::Mono);
    builder.setDataCallback(inputCallback);

    oboe::Result result = builder.openStream(inputStream);

    if (result != oboe::Result::OK) {
        __android_log_print(
            ANDROID_LOG_ERROR, "GONG",
            "Open input failed: %s", oboe::convertToText(result)
        );
        inputStream.reset();
        inputCallback.reset();
        return -1;
    }

    inputCallback->prepareCapture(
        inputStream->getSampleRate(),
        inputStream->getChannelCount()
    );

    inputReference = callback;

    result = inputStream->requestStart();

    if (result != oboe::Result::OK) {
        __android_log_print(
            ANDROID_LOG_ERROR, "GONG",
            "Start input failed: %s", oboe::convertToText(result)
        );
        inputStream->close();
        inputStream.reset();
        inputCallback.reset();
        return -1;
    }

    logBuffers("Input", inputStream.get());

    __android_log_print(
        ANDROID_LOG_INFO, "GONG",
        "Input started: rate=%d, channels=%d, mode=%s, sharing=%s",
        inputStream->getSampleRate(),
        inputStream->getChannelCount(),
        oboe::convertToText(inputStream->getPerformanceMode()),
        oboe::convertToText(inputStream->getSharingMode())
    );

    return 0;
}

int AudioEngine::stopInput() {
    if (inputStream == nullptr) {
        return 0;
    }

    logLatency("Input", inputStream.get());

    logXRuns("Input", inputStream.get());

    const oboe::Result result = inputStream->close();

    __android_log_print(
        ANDROID_LOG_INFO, "GONG",
        "Input close: %s; callbacks: %u",
        oboe::convertToText(result),
        static_cast<unsigned int>(
            inputCallback->calls.load(std::memory_order_relaxed))
    );

    if (result != oboe::Result::OK) {
        return -1;
    }

    const uint32_t count = inputCallback->capturedSamples.load(std::memory_order_acquire);

    __android_log_print(
        ANDROID_LOG_INFO, "GONG",
        "Captured test samples: %u",
        static_cast<unsigned int>(count)
    );

    inputCallback->logCaptureStats();

    const ToneCallback* reference = nullptr;

    if (stream == nullptr && inputReference != nullptr) {
        reference = inputReference.get();
    } else {
        __android_log_print(
            ANDROID_LOG_WARN, "GONG",
            "Delay comparison skipped: stop output first and start it before input"
        );
    }


    inputCallback->logToneCandidates(
        inputStream->getSampleRate(),
        inputStream->getChannelCount(),
        reference
    );

    __android_log_print(
        ANDROID_LOG_INFO, "GONG",
        "Input first callback: %lld ns",
        static_cast<long long>(
            inputCallback->firstCallbackNanos.load(std::memory_order_acquire))
    );

    const int32_t sampleRate = inputStream->getSampleRate();
    const int32_t channels = inputStream->getChannelCount();

    auto samples = inputCallback->releaseCapture();

    if (!samples.empty()) {
        take.samples = std::move(samples);
        take.sampleRate = sampleRate;
        take.channels = channels;

        const double duration = take.samples.size() / (static_cast<double>(sampleRate) * channels);
        
        __android_log_print(
            ANDROID_LOG_INFO, "GONG",
            "Take retained: samples=%zu, rate=%d, channels=%d, duration=%.3f s",
            take.samples.size(),
            static_cast<int>(sampleRate),
            static_cast<int>(channels),
            duration
        );
    }


    inputStream.reset();
    inputCallback.reset();
    inputReference.reset();
    return 0;
}

float AudioEngine::readInputPeak() {
    if (inputCallback == nullptr ||
        inputCallback->calls.load(std::memory_order_relaxed) == 0) {
        
            return -1.0f;
    }

    return inputCallback->peak.exchange(0.0f, std::memory_order_relaxed);
}

extern "C" int gong_audio_start(void) {
    return engine.start();
}

extern "C" int gong_audio_stop(void) {
    return engine.stop();
}

extern "C" int gong_audio_input_start(void) {
    return engine.startInput();
}

extern "C" int gong_audio_input_stop(void) {
    return engine.stopInput();
}

extern "C" float gong_audio_input_peak(void) {
    return engine.readInputPeak();
}

extern "C" int gong_audio_take_play(void) {
    return engine.playTake();
}