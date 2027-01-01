#include <gtest/gtest.h>

#include <cstdlib>
#include <new>
#include <string>

#include "StreamingTestUtils.h"
#include "elem/DefaultNodeTypes.h"
#include "elem/Runtime.h"

thread_local size_t elem::test::numAllocations = 0;
thread_local size_t elem::test::numBytesAllocated = 0;

void* operator new(size_t size) {
    ++elem::test::numAllocations;
    elem::test::numBytesAllocated += size;

    if (auto* result = std::malloc(size == 0 ? 1 : size))
        return result;

    throw std::bad_alloc();
}

void operator delete(void* p) noexcept {
    ++elem::test::numAllocations;
    std::free(p);
}

void operator delete(void* p, size_t) noexcept {
    operator delete(p);
}

namespace {
    using elem::FileStreamer;
    using elem::Playhead;
    using elem::test::ReaderControls;
    using elem::test::TestFile;
    using elem::test::TestReader;

    constexpr size_t blockFrames = elem::detail::streamBlockFrames;
    constexpr size_t outputFrames = 512;
    constexpr size_t hour = 44100 * 60 * 60;

    struct Fixture {
        explicit Fixture(size_t numFrames, FileStreamer::Mode mode = FileStreamer::Mode::Manual, elem::StreamingOptions options = {})
            : streamer(std::make_unique<FileStreamer>(mode))
        {
            file = std::make_unique<elem::StreamedFileResource>(
                *streamer, std::make_unique<TestReader>(TestFile{numFrames}, controls), options);
            stream = file->openStream();
        }

        // Updates and reads like a node does on the audio thread. Returns the number of output
        // frames that weren't in memory.
        size_t play(Playhead& head) {
            auto const allocationsBefore = elem::test::numAllocations;
            size_t numMissing = 0;

            stream->update(&head, 1);

            for (size_t i = 0; i < outputFrames; ++i) {
                if (head.position >= (double) head.end && head.loops)
                    head.position = (double) head.begin;

                if (head.position < 0 || head.position >= (double) head.end)
                    break;

                auto const frame = static_cast<size_t>(head.position);
                auto const* samples = stream->find(frame);

                if (samples == nullptr) {
                    ++numMissing;
                } else if (samples[0] != TestFile::sample(frame, 0) || samples[stream->channelStride()] != TestFile::sample(frame, 1)) {
                    ++numWrong;
                }

                head.position += head.rate;
            }

            numAudioAllocations += elem::test::numAllocations - allocationsBefore;
            return numMissing;
        }

        std::shared_ptr<ReaderControls> controls = std::make_shared<ReaderControls>();
        std::unique_ptr<FileStreamer> streamer;
        std::unique_ptr<elem::StreamedFileResource> file;
        std::shared_ptr<elem::FileStream> stream;
        size_t numWrong = 0;
        size_t numAudioAllocations = 0;
    };

    Playhead headAt(double position, double rate, size_t end) {
        Playhead head;
        head.position = position;
        head.rate = rate;
        head.end = end;
        return head;
    }
}

TEST(FileStreamTests, TheStartIsInMemoryAtOnce) {
    Fixture f(hour);
    EXPECT_EQ(f.controls->numFramesRead, 32768u);

    // No calls to `service`
    auto head = headAt(0, 1, hour);
    for (int i = 0; i < 64; ++i)
        EXPECT_EQ(f.play(head), 0u);

    EXPECT_EQ(f.play(head), outputFrames);
    EXPECT_EQ(f.numWrong, 0u);
}

TEST(FileStreamTests, ReadsTheRightSamplesAtAnyRate) {
    for (double const rate : {0.1, 0.5, 1.0, 1.37, 4.0, 16.0, 100.0}) {
        SCOPED_TRACE(rate);
        Fixture f(hour);
        auto head = headAt(0, rate, hour);

        // The highest rate goes past the start of the file within the first block
        f.stream->update(&head, 1);
        f.streamer->service();

        for (int i = 0; i < 2000; ++i) {
            ASSERT_EQ(f.play(head), 0u);
            f.streamer->service();
        }

        EXPECT_EQ(f.numWrong, 0u);
        EXPECT_EQ(f.numAudioAllocations, 0u);

        // Nothing is read twice, and not more than what's played plus what's ahead
        EXPECT_LE(f.controls->numFramesRead, std::min<double>(hour, head.position) + 32768 + 131072 + blockFrames);
    }
}

TEST(FileStreamTests, PlaysBackwards) {
    Fixture f(hour);
    auto head = headAt(1000000.5, -1.5, hour);
    f.play(head);
    f.streamer->service();
    head.position = 1000000.5;

    while (head.position >= 0) {
        ASSERT_EQ(f.play(head), 0u);
        f.streamer->service();
    }

    EXPECT_EQ(f.numWrong, 0u);
}

TEST(FileStreamTests, KeepsUpWhenTheDirectionChanges) {
    Fixture f(hour);
    auto head = headAt(0, 1, hour);

    for (int i = 0; i < 3000; ++i) {
        head.rate = 3 * std::sin(0.02 * i) + 0.5;
        ASSERT_EQ(f.play(head), 0u) << i;
        f.streamer->service();

        if (head.position < 0)
            head.position = 0;
    }

    EXPECT_EQ(f.numWrong, 0u);
}

TEST(FileStreamTests, LoopsWithoutGaps) {
    Fixture f(hour);
    auto head = headAt(0, 1, 500123);
    head.begin = 100077;
    head.loops = true;

    for (int i = 0; i < 4000; ++i) {
        ASSERT_EQ(f.play(head), 0u);
        f.streamer->service();
    }

    EXPECT_EQ(f.numWrong, 0u);
    EXPECT_EQ(f.numAudioAllocations, 0u);
}

TEST(FileStreamTests, AShortLoopIsReadOnce) {
    Fixture f(hour);
    auto head = headAt(1000000, 1, 1060000);
    head.begin = 1000000;
    head.loops = true;

    f.play(head);
    f.streamer->service();
    auto const numReads = f.controls->numReads.load();

    for (int i = 0; i < 2000; ++i) {
        ASSERT_EQ(f.play(head), 0u);
        f.streamer->service();
    }

    EXPECT_EQ(f.controls->numReads, numReads);
}

TEST(FileStreamTests, TriggeringAgainReadsNothingNew) {
    Fixture f(hour);
    auto head = headAt(1000000, 1, hour);
    f.play(head);
    f.streamer->service();
    auto const numReads = f.controls->numReads.load();

    for (int i = 0; i < 100; ++i) {
        head.position = 1000000;
        ASSERT_EQ(f.play(head), 0u);
        f.streamer->service();
    }

    EXPECT_EQ(f.controls->numReads, numReads);
}

TEST(FileStreamTests, LateDataIsMissingUntilItArrives) {
    Fixture f(hour);
    auto head = headAt(1000000, 1, hour);

    EXPECT_EQ(f.play(head), outputFrames);
    EXPECT_FALSE(f.stream->failedToRead(1000000));
    f.streamer->service();
    EXPECT_EQ(f.play(head), 0u);
    EXPECT_EQ(f.numWrong, 0u);
}

TEST(FileStreamTests, FailedReadsAreReportedAsFailed) {
    for (bool const throws : {false, true}) {
        Fixture f(hour);
        (throws ? f.controls->throws : f.controls->fails) = true;

        auto head = headAt(1000000, 1, hour);
        f.play(head);
        f.streamer->service();

        EXPECT_EQ(f.play(head), outputFrames);
        EXPECT_TRUE(f.stream->failedToRead(1000000));
    }
}

TEST(FileStreamTests, SkipsRequestsThatAreOutOfDate) {
    Fixture f(hour);
    f.controls->recordsPositions = true;

    auto head = headAt(1000000, 1, hour);
    f.play(head);
    head.position = 9000000;
    f.play(head);
    f.streamer->service();

    for (auto const position : f.controls->positions)
        EXPECT_GE(position, 9000000 - blockFrames);
}

TEST(FileStreamTests, ReadsTheMostUrgentFirst) {
    Fixture f(hour);
    f.controls->recordsPositions = true;
    auto const other = f.file->openStream();

    // Both are at the start of a block, but the second gets through it four times as fast
    auto const slow = headAt(100 * blockFrames, 1, hour);
    auto const fast = headAt(1000 * blockFrames, 4, hour);
    f.stream->update(&slow, 1);
    other->update(&fast, 1);
    f.streamer->service();

    std::vector<size_t> const expected {100, 1000, 1001, 1002, 1003};
    for (size_t i = 0; i < expected.size(); ++i)
        EXPECT_EQ(f.controls->positions[i], expected[i] * blockFrames);
}

TEST(FileStreamTests, TwoPlayheadsShareTheMemory) {
    Fixture f(hour);
    Playhead heads[] {headAt(1000000, 1, hour), headAt(20000000, 2, hour)};

    f.stream->update(heads, 2);
    f.streamer->service();
    f.stream->update(heads, 2);

    for (auto const& head : heads) {
        for (size_t i = 0; i < 2 * blockFrames; ++i)
            ASSERT_NE(f.stream->find(static_cast<size_t>(head.position) + i), nullptr);
    }

    EXPECT_LE(f.controls->numFramesRead, 32768u + 131072u);
}

TEST(FileStreamTests, StartOffsetIsReadyForATrigger) {
    Fixture f(hour);
    f.stream->setStartOffset(5000000);
    f.streamer->service();

    // No more calls to `service`
    for (double const rate : {1, -1}) {
        auto head = headAt(5000000, rate, hour);
        for (int i = 0; i < 64; ++i)
            EXPECT_EQ(f.play(head), 0u);
    }

    EXPECT_EQ(f.numWrong, 0u);
    EXPECT_EQ(f.numAudioAllocations, 0u);
}

TEST(FileStreamTests, StartOffsetsThatWereReplacedAreNotRead) {
    Fixture f(hour);
    f.controls->recordsPositions = true;

    for (size_t i = 1; i <= 100; ++i)
        f.stream->setStartOffset(i * 100000);

    f.streamer->service();
    EXPECT_EQ(f.controls->positions, (std::vector<size_t>{(10000000 - 32768) / blockFrames * blockFrames}));
}

TEST(FileStreamTests, StreamsShareStartOffsets) {
    Fixture f(hour);
    auto const other = f.file->openStream();
    f.stream->setStartOffset(5000000);
    other->setStartOffset(5000000);
    f.streamer->service();

    EXPECT_EQ(f.controls->numReads, 2u) << "One for the start of the file, and one for the offset";
}

TEST(FileStreamTests, ShortAndEmptyFilesWork) {
    for (size_t const length : {0, 1, 100, 8192, 8193, 40000}) {
        SCOPED_TRACE(length);
        Fixture f(length);
        f.stream->setStartOffset(length / 2);

        auto head = headAt(0, 1, length);
        head.loops = true;

        for (int i = 0; i < 200; ++i) {
            ASSERT_EQ(f.play(head), 0u);
            f.streamer->service();
        }

        EXPECT_EQ(f.numWrong, 0u);
    }
}

TEST(FileStreamTests, StreamsDoNotUseMoreMemoryThanTheFileNeeds) {
    auto const bytesForStream = [](size_t numFrames) {
        Fixture f(numFrames);
        auto const before = elem::test::numBytesAllocated;
        auto const stream = f.file->openStream();
        return elem::test::numBytesAllocated - before;
    };

    constexpr size_t blockBytes = 2 * sizeof(float) * blockFrames;
    constexpr size_t overhead = 4096;

    // The first four blocks are shared by all streams of a file
    EXPECT_LT(bytesForStream(1000), overhead);
    EXPECT_LT(bytesForStream(4 * blockFrames), overhead);
    EXPECT_LT(bytesForStream(4 * blockFrames + 1), blockBytes + overhead);
    EXPECT_LT(bytesForStream(10 * blockFrames), 6 * blockBytes + overhead);
    EXPECT_LT(bytesForStream(hour), 16 * blockBytes + overhead);
}

TEST(FileStreamTests, FilesThatFitInAStreamAreReadOnce) {
    for (size_t const numBlocks : {5, 6, 7, 12, 20}) {
        SCOPED_TRACE(numBlocks);
        size_t const length = numBlocks * blockFrames - 100;
        Fixture f(length);

        // One pass from the start, which is always in memory
        auto head = headAt(0, 4, length);
        while (head.position < (double) length) {
            ASSERT_EQ(f.play(head), 0u);
            f.streamer->service();
        }

        EXPECT_EQ(f.controls->numFramesRead, length);

        // After that, jumping anywhere is never late
        for (size_t i = 0; i < 500; ++i) {
            head = headAt(double(i * 7919 * 13 % length), i % 2 == 0 ? 3 : -3, length);
            ASSERT_EQ(f.play(head), 0u);
            f.streamer->service();
        }

        EXPECT_EQ(f.controls->numFramesRead, length);
        EXPECT_EQ(f.numWrong, 0u);
    }
}

TEST(FileStreamTests, ReleasesStreamsThatAreNotUsed) {
    Fixture f(hour);
    std::weak_ptr<elem::FileStream> const watched = f.stream;
    f.stream = nullptr;

    EXPECT_FALSE(watched.expired()) << "The audio thread could have been the last to use it";
    f.streamer->service();
    EXPECT_TRUE(watched.expired());
}

TEST(FileStreamTests, StreamsCanOutliveTheStreamerAndTheFile) {
    Fixture f(hour);
    std::weak_ptr<elem::FileStream> const watched = f.stream;
    f.streamer = nullptr;
    f.file = nullptr;

    auto head = headAt(1000000, 1, hour);
    f.stream->setStartOffset(1000000);
    EXPECT_EQ(f.play(head), outputFrames);

    f.stream = nullptr;
    EXPECT_TRUE(watched.expired());
}

// Mostly useful with ThreadSanitizer
TEST(FileStreamTests, WorksWithABackgroundThread) {
    Fixture f(hour, FileStreamer::Mode::Background);
    std::atomic<bool> done { false };
    size_t numPlayed = 0;

    std::thread audio([&] {
        auto head = headAt(0, 1, hour);

        for (int i = 0; i < 3000; ++i) {
            if (i % 50 == 0)
                head.position = (size_t(i) * 7919 * 1000) % hour;

            head.rate = (i / 10) % 3 == 0 ? -2 : 5;
            numPlayed += outputFrames - f.play(head);
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }

        done = true;
    });

    for (size_t i = 0; !done; ++i) {
        f.stream->setStartOffset((i * 104729) % hour);
        auto const other = f.file->openStream();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    audio.join();
    EXPECT_GT(numPlayed, 0u);
    EXPECT_EQ(f.numWrong, 0u);
    EXPECT_EQ(f.numAudioAllocations, 0u);
    EXPECT_FALSE(f.controls->overlapped);
}

// Mostly useful with ThreadSanitizer
TEST(FileStreamTests, StreamsCanChangeStartOffsetsOnDifferentThreads) {
    Fixture f(hour, FileStreamer::Mode::Background);
    std::vector<std::shared_ptr<elem::FileStream>> streams(4);
    std::vector<std::thread> threads;

    for (size_t t = 0; t < streams.size(); ++t) {
        threads.emplace_back([&, t] {
            streams[t] = f.file->openStream();

            // Only a few offsets, so that the streams often share, drop and reuse them
            for (size_t i = 0; i < 3000; ++i)
                streams[t]->setStartOffset((1 + (i * (t + 1)) % 5) * 1000000);

            streams[t]->setStartOffset((1 + t) * 1000000);
        });
    }

    for (auto& thread : threads)
        thread.join();

    f.streamer->service();

    for (size_t t = 0; t < streams.size(); ++t) {
        f.stream = streams[t];
        auto head = headAt((1.0 + t) * 1000000, 1, hour);
        EXPECT_EQ(f.play(head), 0u) << "Stream " << t;
    }

    EXPECT_EQ(f.numWrong, 0u);
    EXPECT_FALSE(f.controls->overlapped);
}

TEST(FileStreamTests, NodesThatNeedAllSamplesRejectStreamedFiles) {
    FileStreamer streamer(FileStreamer::Mode::Manual);
    elem::Runtime<float> runtime(44100.0, 512);
    runtime.addSharedResource("file", std::make_unique<elem::StreamedFileResource>(
        streamer, std::make_unique<TestReader>(TestFile{1000}, std::make_shared<ReaderControls>())));

    int id = 1;
    for (std::string const kind : {"mc.sample", "table", "mc.table", "sampleseq", "sampleseq2", "mc.sampleseq", "mc.sampleseq2", "tapIn", "tapOut"}) {
        SCOPED_TRACE(kind);
        auto const key = kind.rfind("tap", 0) == 0 ? "name" : "path";

        auto const apply = [&](elem::js::Array instruction) {
            elem::js::Array batch;
            batch.push_back(std::move(instruction));
            return runtime.applyInstructions(batch);
        };

        // Create a node, and then set its property
        EXPECT_EQ(apply({0.0, double(id), kind}), elem::ReturnCode::Ok());
        EXPECT_EQ(apply({3.0, double(id), key, "file"}), elem::ReturnCode::InvalidPropertyValue());
        ++id;
    }
}
