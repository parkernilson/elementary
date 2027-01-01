#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "elem/AudioBufferResource.h"
#include "elem/NodeRepr.h"
#include "elem/Renderer.h"
#include "elem/Runtime.h"

// Checks that `sample` and `mc.sample` stay inside of the file, whatever the offsets and the rate.
// Some of these read outside of the file's memory before, which AddressSanitizer reports.

namespace {
    constexpr int blockSize = 512;
    constexpr int fileLength = 1000;

    std::shared_ptr<elem::NodeRepr> constant(std::string key, double value) {
        return elem::NodeRepr::createNode("const", {{"key", key}, {"value", value}}, {});
    }

    // Plays a file in which every sample is 1, for long enough to run far past its end
    std::vector<float> play(std::string const& kind, elem::js::Object props, double rate = 1) {
        constexpr int numBlocks = 20;

        auto resource = std::make_unique<elem::AudioBufferResource>(1, fileLength);
        std::fill_n(resource->getChannelData(0).data(), fileLength, 1.0f);

        auto runtime = std::make_shared<elem::Runtime<float>>(44100.0, blockSize);
        elem::Renderer<float> renderer {runtime};
        runtime->addSharedResource("file", std::move(resource));

        props.insert({"path", "file"});
        std::vector<std::shared_ptr<elem::NodeRepr>> children {constant("trigger", 1)};

        // `sample` takes its rate as a signal, and `mc.sample` as a property
        if (kind == "sample")
            children.push_back(constant("rate", rate));
        else
            props.insert({"playbackRate", rate});

        auto const player = elem::NodeRepr::createNode(kind, std::move(props), std::move(children));
        EXPECT_EQ(renderer.renderGraph({player}).result, elem::ReturnCode::Ok());

        std::vector<float> output(blockSize * numBlocks);

        for (int b = 0; b < numBlocks; ++b) {
            float* channels[] {output.data() + b * blockSize};
            runtime->process(nullptr, 0, channels, 1, blockSize, nullptr);
        }

        return output;
    }

    bool isSilent(std::vector<float> const& output, size_t from = 0) {
        return std::all_of(output.begin() + from, output.end(), [](float x) { return x == 0.0f; });
    }

    class SampleBoundsTests : public testing::TestWithParam<std::string> {};
}

TEST_P(SampleBoundsTests, IsSilentWhenOffsetsLeaveNothingToPlay) {
    std::vector<elem::js::Object> const offsets {
        {{"stopOffset", 1000.0}},
        {{"stopOffset", 1001.0}},
        {{"stopOffset", 1000000.0}},
        {{"startOffset", 1000.0}},
        {{"startOffset", 5000.0}},
        {{"startOffset", 600.0}, {"stopOffset", 400.0}},
        {{"startOffset", 900.0}, {"stopOffset", 900.0}},
    };

    for (std::string const mode : {"trigger", "gate", "loop"}) {
        for (auto props : offsets) {
            SCOPED_TRACE(mode + " " + elem::js::serialize(props));
            props.insert({"mode", mode});
            EXPECT_TRUE(isSilent(play(GetParam(), props)));
        }
    }
}

TEST_P(SampleBoundsTests, IsSilentBeforeTheStartOfTheFile) {
    for (std::string const mode : {"trigger", "gate", "loop"}) {
        SCOPED_TRACE(mode);
        auto const output = play(GetParam(), {{"mode", mode}, {"startOffset", 500.0}}, -1);

        // Quiet, because the graph is still fading in
        EXPECT_GT(output[400], 0.2f);
        EXPECT_TRUE(isSilent(output, 501));
    }
}

TEST_P(SampleBoundsTests, PlaysUntilTheStopOffset) {
    elem::js::Object const offsets {{"startOffset", 100.0}, {"stopOffset", 300.0}};

    auto props = offsets;
    auto const once = play(GetParam(), props);
    EXPECT_GT(once[599], 0.5f);
    EXPECT_TRUE(isSilent(once, 600));

    // A loop keeps going
    props.insert({"mode", "loop"});
    auto const looped = play(GetParam(), props);
    EXPECT_TRUE(std::all_of(looped.begin() + 599, looped.end(), [](float x) { return x > 0.5f; }));
}

INSTANTIATE_TEST_SUITE_P(Nodes, SampleBoundsTests, testing::Values("sample", "mc.sample"), [](auto const& info) {
    return std::string(info.param == "sample" ? "Sample" : "McSample");
});
