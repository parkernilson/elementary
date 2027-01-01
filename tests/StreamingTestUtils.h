#pragma once

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include "elem/FileStreamer.h"

namespace elem::test {
    // Counts allocations and frees on the current thread. Defined in FileStreamTests.cpp.
    extern thread_local size_t numAllocations;
    extern thread_local size_t numBytesAllocated;

    // A generated file, so that an hour of audio takes no memory or disk space
    struct TestFile {
        size_t numFrames = 0;
        size_t numChannels = 2;

        // Different for every frame within reach of a stream, and for each channel
        static float sample(size_t frame, size_t channel) {
            auto const value = 0.1f + 0.8f * static_cast<float>(frame % 65521) / 65521.0f;
            return channel == 0 ? value : -0.5f * value;
        }
    };

    // What a test can see and change about a reader that it gave away
    struct ReaderControls {
        std::atomic<size_t> numReads { 0 };
        std::atomic<size_t> numFramesRead { 0 };
        std::atomic<bool> fails { false };
        std::atomic<bool> throws { false };
        std::atomic<bool> overlapped { false };
        std::atomic<int> delayMs { 0 };

        // In order. Only for tests that read on one thread.
        std::vector<size_t> positions;
        bool recordsPositions = false;
    };

    class TestReader : public AudioFileReader {
    public:
        TestReader(TestFile f, std::shared_ptr<ReaderControls> c) : file(f), controls(std::move(c)) {}

        size_t numChannels() const override { return file.numChannels; }
        size_t numFrames() const override { return file.numFrames; }

        size_t read(size_t start, float* const* channels, size_t count) override {
            std::unique_lock<std::mutex> lock(mutex, std::try_to_lock);

            if (!lock.owns_lock())
                controls->overlapped = true;

            ++controls->numReads;

            if (controls->recordsPositions)
                controls->positions.push_back(start);

            if (auto const delay = controls->delayMs.load(); delay > 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(delay));

            if (controls->throws)
                throw std::runtime_error("The disk is gone");

            if (controls->fails)
                return 0;

            for (size_t c = 0; c < file.numChannels; ++c) {
                for (size_t i = 0; i < count; ++i)
                    channels[c][i] = TestFile::sample(start + i, c);
            }

            controls->numFramesRead += count;
            return count;
        }

    private:
        TestFile const file;
        std::shared_ptr<ReaderControls> const controls;
        std::mutex mutex;
    };
}
