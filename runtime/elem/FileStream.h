#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "LatestValue.h"


namespace elem
{

    //==============================================================================
    // Plays audio files from disk, holding only the parts that are needed soon.
    //
    // The host implements AudioFileReader for its file format, and makes one FileStreamer,
    // which reads in the background. Each file is then added to the runtime as a
    // StreamedFileResource. Every node that plays one opens its own FileStream.
    // (FileStreamer and StreamedFileResource are in FileStreamer.h.)
    //
    // The audio thread decides what to read, because only it knows where the playheads are.
    // It never reads from disk, locks, allocates or frees.

    //==============================================================================
    // Reads an audio file. Implemented by the host.
    class AudioFileReader {
    public:
        virtual ~AudioFileReader() = default;

        virtual size_t numChannels() const = 0;
        virtual size_t numFrames() const = 0;

        // Reads into one array per channel of the file, starting at any frame.
        //
        // Returns the number of frames read. Fewer than requested means that reading failed.
        // Never called on the audio thread, or on two threads at once.
        virtual size_t read(size_t startFrame, float* const* channels, size_t numFrames) = 0;
    };

    struct StreamingOptions {
        // How much to keep at the start of the file, and on each side of the start offsets in use,
        // so that playback can begin in either direction before anything else is read
        size_t startFrames = 32768;

        // How much each node keeps around its playheads, or less if the rest of the file is shorter
        size_t windowFrames = 131072;
    };

    //==============================================================================
    namespace detail
    {
        // Files are read and held in blocks of this many frames
        constexpr size_t streamBlockFrames = 8192;

        // Shared by everything that reads the same file
        struct FileSource {
            explicit FileSource(std::unique_ptr<AudioFileReader> r)
                : reader(std::move(r)), numChannels(reader->numChannels()), numFrames(reader->numFrames()) {}

            // Reads into `dest`, which has `stride` frames for each channel
            size_t read(size_t startFrame, float* dest, size_t stride, size_t count) {
                channels.resize(numChannels);

                for (size_t c = 0; c < numChannels; ++c)
                    channels[c] = dest + c * stride;

                // An exception here would otherwise end the app, as it's on a background thread
                try {
                    return std::min(count, reader->read(startFrame, channels.data(), count));
                } catch (...) {
                    return 0;
                }
            }

            std::unique_ptr<AudioFileReader> const reader;
            size_t const numChannels;
            size_t const numFrames;

        private:
            std::vector<float*> channels;
        };

        // A part of a file that stays in memory for as long as something uses it
        struct PinnedRegion {
            // Holds at least `numFrames` on each side of `frame`
            PinnedRegion(std::shared_ptr<FileSource> s, size_t frame, size_t numFrames)
                : source(std::move(s)), firstBlock((frame - std::min(frame, numFrames)) / streamBlockFrames)
            {
                auto const end = std::min(source->numFrames, frame + numFrames);
                auto const begin = firstBlock * streamBlockFrames;
                endBlock = end > begin ? (end + streamBlockFrames - 1) / streamBlockFrames : firstBlock;
                stride = (endBlock - firstBlock) * streamBlockFrames;
            }

            void allocate() { samples.resize(stride * source->numChannels); }

            void load() {
                allocate();
                auto const begin = firstBlock * streamBlockFrames;
                auto const count = stride == 0 ? 0 : std::min(stride, source->numFrames - begin);
                validFrames = source->read(begin, samples.data(), stride, count);
                ready.store(true, std::memory_order_release);
            }

            bool contains(size_t block) const { return block >= firstBlock && block < endBlock; }

            std::shared_ptr<FileSource> const source;
            size_t const firstBlock;
            size_t endBlock = 0;
            size_t stride = 0;
            size_t validFrames = 0;
            std::vector<float> samples;
            std::atomic<bool> ready { false };
        };

        // Loads regions in the background
        struct RegionLoader {
            virtual ~RegionLoader() = default;

            // Does nothing if it already has the region
            virtual void add(std::shared_ptr<PinnedRegion> region) = 0;
        };

        // A file that's played from disk, and the parts of it that its streams share
        class StreamedFile {
        public:
            StreamedFile(std::shared_ptr<RegionLoader> l, std::unique_ptr<AudioFileReader> reader, StreamingOptions const& o)
                : source(std::make_shared<FileSource>(std::move(reader)))
                , start(std::make_shared<PinnedRegion>(source, 0, std::max<size_t>(1, o.startFrames)))
                , options(o)
                , loader(std::move(l))
            {
                start->load();
            }

            // Returns the region for playing from an offset. It may still have to load.
            // Not for the audio thread. Runtimes that share the file can call this at the same time.
            std::shared_ptr<PinnedRegion> getRegion(size_t startOffset) {
                if (startOffset >= source->numFrames)
                    return start;

                auto region = std::make_shared<PinnedRegion>(source, startOffset, std::max<size_t>(1, options.startFrames));

                if (region->endBlock <= start->endBlock)
                    return start;

                std::lock_guard<std::mutex> lock(mutex);

                for (auto it = regions.begin(); it != regions.end(); /* no increment */)
                    it = it->second.expired() ? regions.erase(it) : std::next(it);

                auto const range = std::make_pair(region->firstBlock, region->endBlock);

                if (auto it = regions.find(range); it != regions.end()) {
                    if (auto existing = it->second.lock()) {
                        // The loader may have just dropped it, if nothing else was using it
                        loader->add(existing);
                        return existing;
                    }
                }

                region->allocate();
                regions.insert_or_assign(range, region);
                loader->add(region);
                return region;
            }

            std::shared_ptr<FileSource> const source;
            std::shared_ptr<PinnedRegion> const start;
            StreamingOptions const options;

        private:
            std::shared_ptr<RegionLoader> const loader;

            // Guards `regions`
            std::mutex mutex;
            std::map<std::pair<size_t, size_t>, std::weak_ptr<PinnedRegion>> regions;
        };
    }

    //==============================================================================
    // Where a voice is in a file, and where it's going
    struct Playhead {
        double position = 0;

        // Frames of the file per frame of output. Negative to play backwards.
        double rate = 1;

        // Which way to read ahead while the rate is 0
        bool forwards = true;

        // Playback stops at `end`, or goes back to `begin` if it loops
        size_t begin = 0;
        size_t end = 0;
        bool loops = false;

        // How much further it can go, such as for a voice that's fading out
        double framesNeeded = std::numeric_limits<double>::max();
    };

    //==============================================================================
    // The parts of a file that one node has in memory.
    //
    // It holds a fixed number of blocks. Each has one owner at a time, given by its state: the
    // background thread while it's Loading, and otherwise the audio thread.
    class FileStream {
    public:
        static constexpr size_t maxPlayheads = 2;

        explicit FileStream(std::shared_ptr<detail::StreamedFile> f)
            : file(std::move(f))
            , source(file->source)
            , fileStart(file->start)
            , slots(std::min(numBlocksAfterStart(), numWindowBlocks()))
            , fitsInSlots(slots.size() == numBlocksAfterStart())
            , samples(slots.size() * blockFrames * source->numChannels)
        {
            plan.resize(slots.size());

            for (size_t i = 0; i < slots.size(); ++i)
                slots[i].samples = samples.data() + i * blockFrames * source->numChannels;
        }

        size_t numChannels() const { return source->numChannels; }
        size_t numFrames() const { return source->numFrames; }

        // Loads the part around `startOffset` in the background, and keeps it until the next call.
        // Not for the audio thread.
        void setStartOffset(size_t startOffset) {
            newStartRegion.push(file->getRegion(startOffset));
        }

        // Anything else that a node needs on the audio thread while it uses this stream. Like the
        // stream itself, it's never freed there. Set this before the audio thread has the stream.
        std::shared_ptr<void> nodeData;

        //==============================================================================
        // For the audio thread

        // Takes the blocks that have arrived, and requests the ones needed next.
        // Call this before reading, once for each block of output.
        void update(Playhead const* playheads, size_t numPlayheads) {
            lastFound = {};
            takeStartRegion();

            for (auto& slot : slots) {
                slot.usable = slot.state.load(std::memory_order_acquire) == State::Ready;
                slot.wanted = false;
            }

            auto const planSize = makePlan(playheads, std::min(numPlayheads, maxPlayheads));
            size_t numMissing = 0;

            // Keep the blocks that we already have or have requested
            for (size_t i = 0; i < planSize; ++i) {
                if (auto* slot = findSlot(plan[i].block)) {
                    slot->wanted = true;
                    slot->urgency.store(plan[i].urgency, std::memory_order_relaxed);
                } else {
                    plan[numMissing++] = plan[i];
                }
            }

            // Also keep what was just played, for rates that change direction
            for (size_t i = 0; i < std::min(numPlayheads, maxPlayheads); ++i)
                keepBlocksBehind(playheads[i]);

            // Cancel requests that are out of date. This fails if it's being read already, and
            // then the slot can be used again once that's done.
            for (auto& slot : slots) {
                auto expected = State::Requested;
                if (!slot.wanted)
                    slot.state.compare_exchange_strong(expected, State::Free, std::memory_order_acq_rel);
            }

            for (size_t i = 0; i < numMissing; ++i) {
                auto* slot = findReplaceableSlot();

                if (slot == nullptr)
                    break;

                slot->block = plan[i].block;
                slot->wanted = true;
                slot->usable = false;
                slot->urgency.store(plan[i].urgency, std::memory_order_relaxed);
                slot->state.store(State::Requested, std::memory_order_release);
            }
        }

        // Returns a frame's samples, or nullptr if they aren't in memory. The sample for a
        // channel is at `channel * channelStride()`.
        float const* find(size_t frame) {
            auto const block = frame / blockFrames;

            if (lastFound.samples == nullptr || lastFound.block != block)
                lastFound = findBlock(block);

            auto const offset = frame - block * blockFrames;

            if (lastFound.samples == nullptr || offset >= lastFound.validFrames)
                return nullptr;

            stride = lastFound.stride;
            return lastFound.samples + offset;
        }

        // The distance between the channels of the frame that `find` returned last
        size_t channelStride() const { return stride; }

        // Whether a frame is missing because reading it failed, and not because it's late
        bool failedToRead(size_t frame) {
            auto const found = findBlock(frame / blockFrames);
            return found.samples != nullptr && frame % blockFrames >= found.validFrames;
        }

    private:
        friend class FileStreamer;

        static constexpr size_t blockFrames = detail::streamBlockFrames;
        static constexpr size_t blocksBehind = 2;
        static constexpr size_t minSlots = blocksBehind + 2;

        enum class State { Free, Requested, Loading, Ready };

        struct Slot {
            std::atomic<State> state { State::Free };

            // Output frames until this is needed
            std::atomic<float> urgency { 0 };

            size_t block = 0;
            size_t validFrames = 0;
            float* samples = nullptr;

            // Only for the audio thread
            bool usable = false;
            bool wanted = false;
        };

        struct Found {
            size_t block = 0;
            float const* samples = nullptr;
            size_t validFrames = 0;
            size_t stride = 0;
        };

        struct PlannedBlock {
            size_t block = 0;
            float urgency = 0;
        };

        // Follows the blocks that a playhead will reach, in order
        struct Path {
            Path() = default;

            Path(Playhead const& p, size_t numFrames) : head(p) {
                if (numFrames == 0 || head.position < 0)
                    return;

                // Interpolation also reads the frame after the position
                lastFrame = std::min(head.end, numFrames - 1);

                if (head.position >= (double) head.end) {
                    if (!head.loops || head.begin >= head.end)
                        return;

                    head.position = (double) head.begin;
                }

                auto const frame = static_cast<size_t>(head.position);
                block = (isForwards() ? frame : std::min(frame + 1, numFrames - 1)) / blockFrames;
                done = false;
            }

            bool isForwards() const { return head.rate == 0 ? head.forwards : head.rate > 0; }
            float urgency() const { return static_cast<float>(distance / std::max(std::abs(head.rate), 1e-3)); }

            void advance() {
                if (!isForwards()) {
                    distance = head.position - (double) (block * blockFrames);
                    done = block == 0;
                    block = done ? 0 : block - 1;
                } else if ((block + 1) * blockFrames <= lastFrame) {
                    ++block;
                    distance = lapStart + (double) (block * blockFrames) - lapPosition();
                } else if (head.loops && head.begin < head.end) {
                    lapStart += (double) head.end - lapPosition();
                    isFirstLap = false;
                    block = head.begin / blockFrames;
                    distance = lapStart;
                } else {
                    done = true;
                }

                if (distance > head.framesNeeded)
                    done = true;
            }

            double lapPosition() const { return isFirstLap ? head.position : (double) head.begin; }

            Playhead head;
            size_t lastFrame = 0;
            size_t block = 0;
            double distance = 0;
            double lapStart = 0;
            bool isFirstLap = true;
            bool done = true;
        };

        // The start of the file always stays in memory, so these are all that could be read
        size_t numBlocksAfterStart() const {
            auto const numBlocks = (source->numFrames + blockFrames - 1) / blockFrames;
            return numBlocks - std::min(numBlocks, fileStart->endBlock);
        }

        size_t numWindowBlocks() const {
            return std::max(minSlots, (file->options.windowFrames + blockFrames - 1) / blockFrames);
        }

        // Lists the blocks that are needed next, most urgent first
        size_t makePlan(Playhead const* playheads, size_t numPlayheads) {
            std::array<Path, maxPlayheads> paths;

            for (size_t i = 0; i < numPlayheads; ++i)
                paths[i] = Path(playheads[i], source->numFrames);

            // If everything fits, nothing has to make room for the blocks behind
            auto const maxPlanned = fitsInSlots ? slots.size() : slots.size() - blocksBehind;
            auto const maxSteps = 2 * (slots.size() + fileStart->endBlock);
            size_t planned = 0;

            // A loop never ends, so also limit the steps
            for (size_t step = 0; step < maxSteps && planned < maxPlanned; ++step) {
                Path* next = nullptr;

                for (auto& path : paths) {
                    if (!path.done && (next == nullptr || path.urgency() < next->urgency()))
                        next = &path;
                }

                if (next == nullptr)
                    break;

                auto const block = next->block;
                auto const isPlanned = std::any_of(plan.begin(), plan.begin() + (ptrdiff_t) planned, [&](auto const& p) {
                    return p.block == block;
                });

                // The start of the file always stays in memory. The start region doesn't, as the
                // offset can change while this plays, so its blocks are requested as well.
                if (!isPlanned && !fileStart->contains(block))
                    plan[planned++] = { block, next->urgency() };

                next->advance();
            }

            return planned;
        }

        void keepBlocksBehind(Playhead const& head) {
            if (head.position < 0)
                return;

            auto const forwards = head.rate == 0 ? head.forwards : head.rate > 0;
            auto const block = static_cast<size_t>(head.position) / blockFrames;

            for (size_t i = 1; i <= blocksBehind; ++i) {
                if (forwards && block < i)
                    return;

                if (auto* slot = findSlot(forwards ? block - i : block + i); slot != nullptr && slot->usable)
                    slot->wanted = true;
            }
        }

        Slot* findSlot(size_t block) {
            for (auto& slot : slots) {
                if (slot.block == block && slot.state.load(std::memory_order_relaxed) != State::Free)
                    return &slot;
            }

            return nullptr;
        }

        Slot* findReplaceableSlot() {
            Slot* result = nullptr;

            for (auto& slot : slots) {
                auto const state = slot.state.load(std::memory_order_acquire);

                if (state == State::Free)
                    return &slot;

                if (state == State::Ready && !slot.wanted)
                    result = &slot;
            }

            return result;
        }

        Found findBlock(size_t block) const {
            for (auto const* region : { fileStart.get(), startRegion.get(), previousStartRegion.get() }) {
                if (region != nullptr && region->contains(block) && region->ready.load(std::memory_order_acquire)) {
                    auto const offset = (block - region->firstBlock) * blockFrames;
                    auto const valid = region->validFrames > offset ? std::min(blockFrames, region->validFrames - offset) : 0;
                    return { block, region->samples.data() + offset, valid, region->stride };
                }
            }

            for (auto const& slot : slots) {
                if (slot.usable && slot.block == block)
                    return { block, slot.samples, slot.validFrames, blockFrames };
            }

            return {};
        }

        // A voice can still be playing from the region before, so that stays for one more change
        void takeStartRegion() {
            std::shared_ptr<detail::PinnedRegion> next;

            if (newStartRegion.pop(next)) {
                previousStartRegion = std::move(startRegion);
                startRegion = std::move(next);
            }
        }

        // For the background thread. Takes a request, unless it was cancelled, and reads it.
        bool load(Slot& slot) {
            auto expected = State::Requested;

            if (!slot.state.compare_exchange_strong(expected, State::Loading, std::memory_order_acq_rel))
                return false;

            auto const begin = slot.block * blockFrames;
            slot.validFrames = source->read(begin, slot.samples, blockFrames, std::min(blockFrames, source->numFrames - begin));
            slot.state.store(State::Ready, std::memory_order_release);
            return true;
        }

        std::shared_ptr<detail::StreamedFile> const file;
        std::shared_ptr<detail::FileSource> const source;
        std::shared_ptr<detail::PinnedRegion> const fileStart;

        LatestValue<std::shared_ptr<detail::PinnedRegion>> newStartRegion;
        std::shared_ptr<detail::PinnedRegion> startRegion;
        std::shared_ptr<detail::PinnedRegion> previousStartRegion;

        std::vector<Slot> slots;

        // Whether there's a slot for every block after the start of the file
        bool const fitsInSlots;
        std::vector<float> samples;
        std::vector<PlannedBlock> plan;

        Found lastFound;
        size_t stride = 0;
    };

} // namespace elem
