#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "StreamingTestUtils.h"
#include "elem/AudioBufferResource.h"
#include "elem/NodeRepr.h"
#include "elem/Renderer.h"
#include "elem/Runtime.h"
#include "elem/lib/NodeUtils.h"

// Plays the same file from memory and from disk, and checks that they sound the same

namespace {
    using elem::FileStreamer;
    using elem::js::Number;
    using elem::test::ReaderControls;
    using elem::test::TestFile;
    using elem::test::TestReader;

    constexpr size_t blockSize = 512;
    constexpr size_t fileLength = 600000;
    constexpr size_t hour = 44100 * 60 * 60;

    struct Signals {
        std::function<float(size_t)> gate = [](size_t) { return 1.0f; };
        std::function<double(size_t)> rate = [](size_t) { return 1.0; };
    };

    std::unique_ptr<elem::AudioBufferResource> inMemory(size_t begin, size_t end) {
        auto result = std::make_unique<elem::AudioBufferResource>(2, end - begin);

        for (size_t c = 0; c < 2; ++c) {
            auto* samples = result->getChannelData(c).data();
            for (size_t i = begin; i < end; ++i)
                samples[i - begin] = TestFile::sample(i, c);
        }

        return result;
    }

    // A runtime that plays one file
    struct Player {
        explicit Player(std::string k) : kind(std::move(k)) {}

        void addStreamed(size_t length, std::string const& name = "file") {
            runtime->addSharedResource(name, std::make_unique<elem::StreamedFileResource>(
                streamer, std::make_unique<TestReader>(TestFile{length}, controls)));
        }

        void render(elem::js::Object props) {
            props.insert({{"key", "player"}, {"name", "player"}});
            props.insert({"path", "file"});

            auto const input = [](int channel) {
                return elem::NodeRepr::createNode("in", {{"channel", Number(channel)}}, {});
            };

            auto const node = elem::NodeRepr::createNode(kind, std::move(props), {input(0), input(1)});
            auto const graph = kind == "mc.sample" ? elem::lib::unpack(node, 2) : std::vector{node};
            ASSERT_EQ(renderer.renderGraph(graph).result, elem::ReturnCode::Ok());
        }

        // Adds to `output`, and to `secondOutput` for the second channel
        void play(size_t numBlocks, Signals const& signals, bool isOnTime = true) {
            for (size_t b = 0; b < numBlocks; ++b) {
                std::vector<float> gate(blockSize);
                std::vector<float> rate(blockSize);
                std::vector<float> block(blockSize);
                std::vector<float> secondBlock(blockSize);

                for (size_t i = 0; i < blockSize; ++i, ++time) {
                    gate[i] = signals.gate(time);
                    rate[i] = static_cast<float>(signals.rate(time));
                }

                float const* inputs[] {gate.data(), rate.data()};
                float* outputs[] {block.data(), secondBlock.data()};

                auto const allocationsBefore = elem::test::numAllocations;
                runtime->process(inputs, 2, outputs, 2, blockSize, nullptr);
                numAudioAllocations += elem::test::numAllocations - allocationsBefore;

                output.insert(output.end(), block.begin(), block.end());
                secondOutput.insert(secondOutput.end(), secondBlock.begin(), secondBlock.end());

                if (isOnTime)
                    streamer.service();
            }
        }

        // Returns the number of frames in events of this type
        double takeEvents(std::string const& type) {
            double frames = 0;

            runtime->processQueuedEvents([&](std::string const& t, elem::js::Value event) {
                if (t == type) {
                    frames += (Number) event.getObject().at("frames");
                    EXPECT_EQ((elem::js::String) event.getObject().at("source"), "player");
                    EXPECT_EQ((elem::js::String) event.getObject().at("path"), "file");
                }
            });

            return frames;
        }

        std::string const kind;
        FileStreamer streamer { FileStreamer::Mode::Manual };
        std::shared_ptr<ReaderControls> controls = std::make_shared<ReaderControls>();
        std::shared_ptr<elem::Runtime<float>> runtime = std::make_shared<elem::Runtime<float>>(44100.0, blockSize);
        elem::Renderer<float> renderer { runtime };
        std::vector<float> output;
        std::vector<float> secondOutput;
        size_t time = 0;
        size_t numAudioAllocations = 0;
    };

    float peak(std::vector<float> const& x) {
        return std::abs(*std::max_element(x.begin(), x.end(), [](float a, float b) { return std::abs(a) < std::abs(b); }));
    }

    float largestStep(std::vector<float> const& x, size_t begin, size_t end) {
        float result = 0;
        for (size_t i = begin + 1; i < end; ++i)
            result = std::max(result, std::abs(x[i] - x[i - 1]));
        return result;
    }

    void expectSame(Player const& actual, Player const& expected) {
        ASSERT_EQ(actual.output.size(), expected.output.size());
        EXPECT_GT(peak(expected.output), 0.1f) << "The output is silent, so it checks nothing";

        for (size_t i = 0; i < expected.output.size(); ++i)
            ASSERT_EQ(actual.output[i], expected.output[i]) << "at frame " << i;

        if (expected.kind == "mc.sample")
            EXPECT_GT(peak(expected.secondOutput), 0.05f);

        for (size_t i = 0; i < expected.secondOutput.size(); ++i)
            ASSERT_EQ(actual.secondOutput[i], expected.secondOutput[i]) << "at frame " << i << " of the second channel";
    }

    struct Scenario {
        std::string name;
        elem::js::Object props;
        Signals signals;
        size_t numBlocks = 1500;
    };

    void PrintTo(Scenario const& scenario, std::ostream* os) {
        *os << scenario.name;
    }

    float pulse(size_t time, size_t period, size_t length) {
        return time % period < length ? 1.0f : 0.0f;
    }

    std::vector<Scenario> scenarios() {
        auto const always = [](size_t) { return 1.0f; };
        auto const atRate = [](double rate) { return [=](size_t) { return rate; }; };

        return {
            {"WholeFile", {}, {}},
            {"Loop", {{"mode", "loop"}}, {}, 3000},
            {"LoopWithOffsets", {{"mode", "loop"}, {"startOffset", 100077.0}, {"stopOffset", 123456.0}}, {}, 3000},
            {"ShortLoop", {{"mode", "loop"}, {"startOffset", 300000.0}, {"stopOffset", 299000.0}}, {always, atRate(1.3)}},
            {"Triggers", {{"startOffset", 200000.0}}, {[](size_t t) { return pulse(t, 7001, 100); }}},
            {"FastTriggers", {{"startOffset", 200000.0}}, {[](size_t t) { return pulse(t, 301, 100); }}},
            {"Gate", {{"mode", "gate"}, {"startOffset", 200000.0}}, {[](size_t t) { return pulse(t, 30011, 20000); }}},
            {"SlowRate", {{"mode", "loop"}}, {always, atRate(0.13)}},
            {"FastRate", {{"mode", "loop"}, {"startOffset", 50000.0}}, {always, atRate(15.7)}},
            {"StartsNearTheEnd", {{"mode", "loop"}, {"startOffset", 599000.0}}, {}},
        };
    }

    // `sample` takes its rate as a signal, so it can change within a block
    std::vector<Scenario> changingRates() {
        auto const always = [](size_t) { return 1.0f; };

        return {
            {"Sweep", {{"mode", "loop"}}, {always, [](size_t t) { return 0.1 + 8.0 * (t % 100000) / 100000.0; }}},
            {"Vibrato", {{"mode", "loop"}, {"startOffset", 200000.0}}, {always, [](size_t t) { return 1.0 + 0.5 * std::sin(t * 0.001); }}},
            {"AudioRate", {{"mode", "loop"}, {"startOffset", 200000.0}}, {always, [](size_t t) { return 1.0 + 4.0 * std::sin(t * 0.3); }}},
            {"Jumps", {{"mode", "loop"}}, {always, [](size_t t) { return t / 3000 % 2 == 0 ? 0.25 : 12.0; }}},
            {"Stops", {{"startOffset", 200000.0}}, {always, [](size_t t) { return t / 5000 % 2 == 0 ? 1.0 : 0.0; }}},
            {"Scratching", {{"startOffset", 300000.0}}, {always, [](size_t t) { return 3.0 * std::cos(t * 0.0002); }}},
            {"Backwards", {{"startOffset", 590000.0}}, {always, [](size_t) { return -1.0; }}},
            {"FastBackwards", {{"startOffset", 590000.0}}, {[](size_t t) { return pulse(t, 20011, 100); }, [](size_t) { return -7.3; }}},
        };
    }

    void expectStreamedSoundsTheSame(std::string const& kind, Scenario const& scenario) {
        Player memory(kind);
        Player streamed(kind);
        memory.runtime->addSharedResource("file", inMemory(0, fileLength));
        streamed.addStreamed(fileLength);

        for (auto* player : {&memory, &streamed}) {
            // `mc.sample` takes its rate as a property instead of a signal
            auto props = scenario.props;
            props.insert({"playbackRate", scenario.signals.rate(0)});
            player->render(props);

            // Load the start offset before the first trigger
            player->streamer.service();
            player->play(1, {[](size_t) { return 0.0f; }, scenario.signals.rate});
            player->play(scenario.numBlocks, scenario.signals);
        }

        expectSame(streamed, memory);
        EXPECT_EQ(streamed.takeEvents("streamLate"), 0);
        EXPECT_EQ(streamed.numAudioAllocations, 0u);
    }

    class StreamedPlaybackTests : public testing::TestWithParam<Scenario> {};
    class ChangingRateTests : public testing::TestWithParam<Scenario> {};
    class StreamingNodeTests : public testing::TestWithParam<std::string> {};
}

TEST_P(StreamedPlaybackTests, SampleSoundsTheSame) {
    expectStreamedSoundsTheSame("sample", GetParam());
}

TEST_P(StreamedPlaybackTests, McSampleSoundsTheSame) {
    expectStreamedSoundsTheSame("mc.sample", GetParam());
}

INSTANTIATE_TEST_SUITE_P(Scenarios, StreamedPlaybackTests, testing::ValuesIn(scenarios()), [](auto const& info) {
    return info.param.name;
});

TEST_P(ChangingRateTests, SampleSoundsTheSame) {
    expectStreamedSoundsTheSame("sample", GetParam());
}

INSTANTIATE_TEST_SUITE_P(Scenarios, ChangingRateTests, testing::ValuesIn(changingRates()), [](auto const& info) {
    return info.param.name;
});

TEST(McSampleStreamingTests, SoundsTheSameWhenTheRateChanges) {
    Player memory("mc.sample");
    Player streamed("mc.sample");
    memory.runtime->addSharedResource("file", inMemory(0, fileLength));
    streamed.addStreamed(fileLength);

    for (auto* player : {&memory, &streamed}) {
        for (size_t i = 0; i < 500; ++i) {
            player->render({{"mode", "loop"}, {"startOffset", 300000.0}, {"playbackRate", 1.0 + 5.0 * std::sin(0.05 * i)}});
            player->streamer.service();
            player->play(2, {[](size_t t) { return pulse(t, 40000, 20000); }});
        }
    }

    expectSame(streamed, memory);
    EXPECT_EQ(streamed.takeEvents("streamLate"), 0);
    EXPECT_EQ(streamed.numAudioAllocations, 0u);
}

TEST_P(StreamingNodeTests, OffsetsCanChangeWhilePlaying) {
    Player memory(GetParam());
    Player streamed(GetParam());
    memory.runtime->addSharedResource("file", inMemory(0, fileLength));
    streamed.addStreamed(fileLength);

    for (auto* player : {&memory, &streamed}) {
        for (size_t i = 0; i < 60; ++i) {
            player->render({{"startOffset", Number((i * 77777) % 500000)}, {"stopOffset", Number(i * 1000)}});
            player->streamer.service();
            player->play(20, {[](size_t t) { return pulse(t, 9000, 4000); }});
        }
    }

    expectSame(streamed, memory);
    EXPECT_EQ(streamed.takeEvents("streamLate"), 0);
}

TEST_P(StreamingNodeTests, PlaysTheEndOfAnHour) {
    constexpr size_t start = hour - 300001;
    Player memory(GetParam());
    Player streamed(GetParam());
    memory.runtime->addSharedResource("file", inMemory(start, hour));
    streamed.addStreamed(hour);

    memory.render({{"mode", "loop"}});
    streamed.render({{"mode", "loop"}, {"startOffset", Number(start)}});
    streamed.streamer.service();

    for (auto* player : {&memory, &streamed})
        player->play(1500, {});

    expectSame(streamed, memory);
}

TEST_P(StreamingNodeTests, LateDataFadesAndStaysInTime) {
    Player memory(GetParam());
    Player streamed(GetParam());
    memory.runtime->addSharedResource("file", inMemory(0, fileLength));
    streamed.addStreamed(fileLength);

    for (auto* player : {&memory, &streamed}) {
        player->render({});
        player->play(100, {}, false);
        player->play(100, {});
    }

    // The first 32768 frames are always in memory, which is 64 blocks
    size_t const gapStart = 64 * blockSize;
    size_t const gapEnd = 101 * blockSize;
    size_t const fade = 221;

    for (size_t i = 0; i < streamed.output.size(); ++i) {
        if (i < gapStart - 1 || i >= gapEnd + fade)
            ASSERT_EQ(streamed.output[i], memory.output[i]) << i;
        else if (i >= gapStart + fade && i < gapEnd)
            ASSERT_EQ(streamed.output[i], 0.0f) << i;
    }

    // It fades over 5ms, so there's no click at either end
    EXPECT_LT(largestStep(streamed.output, gapStart - 2, gapEnd + 2 * fade), 0.01f);

    // Interpolation reads one frame ahead
    EXPECT_EQ(streamed.takeEvents("streamLate"), double(gapEnd - gapStart + 1));
    EXPECT_EQ(streamed.takeEvents("streamLate"), 0);
    EXPECT_EQ(streamed.takeEvents("streamError"), 0);
}

TEST_P(StreamingNodeTests, FailedReadsAreSilentAndReported) {
    Player streamed(GetParam());
    streamed.addStreamed(fileLength);
    streamed.controls->fails = true;
    streamed.render({});
    streamed.play(200, {});

    EXPECT_EQ(streamed.output.back(), 0.0f);
    EXPECT_GT(streamed.takeEvents("streamError"), 0);
    EXPECT_EQ(streamed.takeEvents("streamLate"), 0);
}

// These read outside of the file before
TEST_P(StreamingNodeTests, OffsetsPastTheFileAreSilent) {
    std::vector<elem::js::Object> const offsets {
        {{"stopOffset", 1000.0}},
        {{"stopOffset", 1001.0}},
        {{"stopOffset", 1e12}},
        {{"startOffset", 1000.0}},
        {{"startOffset", 5000.0}},
        {{"startOffset", 1e12}},
        {{"startOffset", 600.0}, {"stopOffset", 400.0}},
        {{"startOffset", 900.0}, {"stopOffset", 900.0}},
    };

    for (bool const isStreamed : {false, true}) {
        for (std::string const mode : {"trigger", "gate", "loop"}) {
            for (auto props : offsets) {
                SCOPED_TRACE(mode + " " + elem::js::serialize(props) + (isStreamed ? " streamed" : ""));
                Player player(GetParam());

                if (isStreamed)
                    player.addStreamed(1000);
                else
                    player.runtime->addSharedResource("file", inMemory(0, 1000));

                props.insert({"mode", mode});
                player.render(props);
                player.play(20, {});
                EXPECT_EQ(peak(player.output), 0.0f);
            }
        }
    }
}

TEST_P(StreamingNodeTests, RejectsNegativeOffsets) {
    Player player(GetParam());
    player.addStreamed(1000);
    player.render({});

    auto const node = [&](double offset) {
        return elem::NodeRepr::createNode(player.kind, {{"key", "other"}, {"path", "file"}, {"startOffset", offset}}, {});
    };

    EXPECT_EQ(player.renderer.renderGraph({node(-1)}).result, elem::ReturnCode::InvalidPropertyValue());
}

TEST_P(StreamingNodeTests, CanSwitchBetweenFilesInMemoryAndOnDisk) {
    Player player(GetParam());
    player.addStreamed(fileLength);
    player.runtime->addSharedResource("memory", inMemory(0, fileLength));

    for (int i = 0; i < 20; ++i) {
        player.render({{"path", i % 2 == 0 ? "file" : "memory"}, {"mode", "loop"}});
        player.play(10, {[](size_t t) { return pulse(t, 1000, 500); }});
        EXPECT_GT(peak(player.output), 0.05f);
        player.output.clear();
    }

    EXPECT_EQ(player.numAudioAllocations, 0u);

    // Nothing holds on to a file that isn't played anymore
    player.runtime->pruneSharedResources();
    auto keys = player.runtime->getSharedResourceMapKeys();
    std::vector<std::string> names;
    for (auto const& key : keys)
        names.push_back(key);
    EXPECT_EQ(names, std::vector<std::string>{"memory"});
}

INSTANTIATE_TEST_SUITE_P(Nodes, StreamingNodeTests, testing::Values("sample", "mc.sample"), [](auto const& info) {
    return std::string(info.param == "sample" ? "Sample" : "McSample");
});
