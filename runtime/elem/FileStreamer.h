#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "FileStream.h"
#include "SharedResource.h"
#include "Types.h"


namespace elem
{

    //==============================================================================
    // Reads for every FileStream in the background.
    //
    // The host makes one, and keeps it for as long as it plays files.
    class FileStreamer {
    public:
        enum class Mode {
            // Reads on a thread of its own
            Background,

            // Reads only when the host calls `service`. Use this to read on a thread with a
            // certain priority, or before each block when rendering offline.
            Manual,
        };

        explicit FileStreamer(Mode mode = Mode::Background)
            : state(std::make_shared<Registry>())
        {
            if (mode == Mode::Background)
                thread = std::thread([this] { run(); });
        }

        ~FileStreamer() {
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                state->closed = true;
            }

            state->changed.notify_all();

            if (thread.joinable())
                thread.join();

            // These refer back to the registry, so this also lets it go
            std::lock_guard<std::mutex> lock(state->mutex);
            state->streams.clear();
            state->regions.clear();
        }

        FileStreamer(FileStreamer const&) = delete;
        FileStreamer& operator=(FileStreamer const&) = delete;

        // Reads everything that's been requested, most urgent first. Not for the audio thread.
        void service() {
            std::lock_guard<std::mutex> serviceLock(serviceMutex);
            bool didRead = true;

            while (didRead && !state->closed) {
                // Look again after every read, as something more urgent can be new
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    state->removeUnused();
                    streams = state->streams;
                    regions = state->regions;
                }

                didRead = loadMostUrgent();
                streams.clear();
                regions.clear();
            }
        }

    private:
        friend class StreamedFileResource;

        // Holds a reference to everything that the audio thread uses, so that the audio thread
        // never holds the last one, and never has to free it.
        struct Registry : detail::RegionLoader {
            void add(std::shared_ptr<FileStream> stream) {
                addTo(streams, std::move(stream));
            }

            void add(std::shared_ptr<detail::PinnedRegion> region) override {
                addTo(regions, std::move(region));
            }

            // Call with the mutex locked
            void removeUnused() {
                auto const isUnused = [](auto const& item) { return item.use_count() == 1; };
                streams.erase(std::remove_if(streams.begin(), streams.end(), isUnused), streams.end());
                regions.erase(std::remove_if(regions.begin(), regions.end(), isUnused), regions.end());
            }

            std::mutex mutex;
            std::condition_variable changed;
            std::vector<std::shared_ptr<FileStream>> streams;
            std::vector<std::shared_ptr<detail::PinnedRegion>> regions;
            std::atomic<bool> closed { false };

        private:
            template <typename T>
            void addTo(std::vector<T>& items, T item) {
                {
                    std::lock_guard<std::mutex> lock(mutex);

                    if (closed)
                        return;

                    if (std::find(items.begin(), items.end(), item) != items.end())
                        return;

                    items.push_back(std::move(item));
                }

                changed.notify_all();
            }
        };

        // Returns false if there was nothing to read
        bool loadMostUrgent() {
            // A trigger can need a new start region at any time, but a playhead about to run out
            // comes first
            constexpr float regionUrgency = 8192;

            auto lowest = std::numeric_limits<float>::infinity();
            FileStream* stream = nullptr;
            FileStream::Slot* slot = nullptr;
            detail::PinnedRegion* region = nullptr;

            for (auto const& s : streams) {
                for (auto& candidate : s->slots) {
                    if (candidate.state.load(std::memory_order_relaxed) != FileStream::State::Requested)
                        continue;

                    if (auto const urgency = candidate.urgency.load(std::memory_order_relaxed); urgency < lowest) {
                        lowest = urgency;
                        stream = s.get();
                        slot = &candidate;
                    }
                }
            }

            if (lowest > regionUrgency) {
                // The newest first. The registry and `regions` hold two references, so a region
                // without any others has been replaced before it was needed.
                for (auto it = regions.rbegin(); it != regions.rend() && region == nullptr; ++it) {
                    if (!(*it)->ready.load(std::memory_order_relaxed) && it->use_count() > 2)
                        region = it->get();
                }
            }

            if (region != nullptr)
                region->load();
            else if (slot != nullptr)
                stream->load(*slot);

            return region != nullptr || slot != nullptr;
        }

        void run() {
            while (!state->closed) {
                service();

                std::unique_lock<std::mutex> lock(state->mutex);
                auto const isClosed = [this] { return state->closed.load(); };

                // The audio thread can't safely wake this one, so look for requests regularly
                // while there are any streams
                if (state->streams.empty())
                    state->changed.wait(lock, [&] { return isClosed() || !state->streams.empty(); });
                else
                    state->changed.wait_for(lock, std::chrono::milliseconds(10), isClosed);
            }
        }

        std::shared_ptr<Registry> const state;

        // Held while reading, so that no reader is used on two threads at once
        std::mutex serviceMutex;
        std::vector<std::shared_ptr<FileStream>> streams;
        std::vector<std::shared_ptr<detail::PinnedRegion>> regions;

        std::thread thread;
    };

    //==============================================================================
    // A file that is played from disk. Its samples are never all in memory, so it has no
    // channel data, and only works with nodes that can stream.
    class StreamedFileResource : public SharedResource {
    public:
        // Reads the start of the file, so don't call this on the audio thread, and preferably not
        // on a thread that shouldn't wait for the disk
        StreamedFileResource(FileStreamer& streamer, std::unique_ptr<AudioFileReader> reader, StreamingOptions const& options = {})
            : registry(streamer.state)
            , file(std::make_shared<detail::StreamedFile>(registry, std::move(reader), options))
        {
        }

        BufferView<float> getChannelData(size_t) override { return BufferView<float>(nullptr, 0); }
        size_t numChannels() override { return file->source->numChannels; }
        size_t numSamples() override { return file->source->numFrames; }

        bool isStreamed() const override { return true; }

        std::shared_ptr<FileStream> openStream() override {
            auto stream = std::make_shared<FileStream>(file);
            registry->add(stream);
            return stream;
        }

    private:
        std::shared_ptr<FileStreamer::Registry> const registry;
        std::shared_ptr<detail::StreamedFile> const file;
    };

} // namespace elem
