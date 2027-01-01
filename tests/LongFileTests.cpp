#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "elem/AudioBufferResource.h"
#include "elem/NodeRepr.h"
#include "elem/Renderer.h"
#include "elem/Runtime.h"

// A 32-bit float can't hold every whole number above 2^24, which is 6.3 minutes at 44.1 kHz.
// These tests check that playback after that point is as exact as at the start of a file.

namespace {
    constexpr int blockSize = 512;
    constexpr int numBlocks = 8;
    constexpr size_t firstInexactFrame = (size_t(1) << 24) + 1;

    std::shared_ptr<elem::NodeRepr> constant(std::string key, double value) {
        return elem::NodeRepr::createNode("const", {{"key", key}, {"value", value}}, {});
    }

    // Plays a file that is silent up to startOffset, and then has the same sound for any offset
    std::vector<float> playFrom(std::string const& kind, size_t startOffset) {
        constexpr size_t soundLength = blockSize * numBlocks;
        constexpr double rate = 0.5;

        auto resource = std::make_unique<elem::AudioBufferResource>(1, startOffset + soundLength);
        auto* sound = resource->getChannelData(0).data() + startOffset;

        for (size_t i = 0; i < soundLength; ++i)
            sound[i] = std::sin(0.3f * static_cast<float>(i) + 1.0f);

        auto runtime = std::make_shared<elem::Runtime<float>>(44100.0, blockSize);
        elem::Renderer<float> renderer {runtime};
        runtime->addSharedResource("file", std::move(resource));

        elem::js::Object props {{"path", "file"}, {"startOffset", elem::js::Number(startOffset)}};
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

    class LongFileTests : public testing::TestWithParam<std::string> {};
}

TEST_P(LongFileTests, StartOffsetIsExactInLongFiles) {
    auto const expected = playFrom(GetParam(), 0);

    EXPECT_GT(*std::max_element(expected.begin(), expected.end()), 0.5f) << "The output is silent, so it checks nothing";

    // As floats, the first of these rounds down and the second rounds up
    EXPECT_EQ(playFrom(GetParam(), firstInexactFrame), expected);
    EXPECT_EQ(playFrom(GetParam(), firstInexactFrame + 2), expected);
}

INSTANTIATE_TEST_SUITE_P(Nodes, LongFileTests, testing::Values("sample", "mc.sample"), [](auto const& info) {
    return std::string(info.param == "sample" ? "Sample" : "McSample");
});
