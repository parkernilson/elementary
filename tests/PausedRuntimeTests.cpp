#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "elem/AudioBufferResource.h"
#include "elem/LatestValue.h"
#include "elem/NodeRepr.h"
#include "elem/Renderer.h"
#include "elem/Runtime.h"
#include "elem/lib/NodeUtils.h"

// A host can keep rendering graphs while its audio engine is paused, so any number of updates
// can arrive before the next call to Runtime::process(). Only the newest of each matters.
// These tests check that it is never lost, however many updates came before it.

namespace {
    using Node = std::shared_ptr<elem::NodeRepr>;
    using Graph = std::vector<Node>;

    constexpr int blockSize = 512;
    constexpr int numChannels = 2;
    constexpr int resourceLength = 4410;

    Node node(std::string kind, elem::js::Object props, Graph children = {}) {
        return elem::NodeRepr::createNode(std::move(kind), std::move(props), std::move(children));
    }

    Node constant(std::string key, double value) {
        return node("const", {{"key", key}, {"value", value}});
    }

    Node phasor(double frequency) {
        return node("phasor", {}, {constant("hz" + std::to_string(frequency), frequency)});
    }

    Node clock() {
        return node("le", {}, {phasor(150), constant("half", 0.5)});
    }

    // Time in seconds, looping every half second
    Node time() {
        return node("mul", {}, {phasor(2), constant("period", 0.5)});
    }

    // Cycles through 1 to n for updates, so that none of them returns to the initial graph's 0
    int cycle(int i, int n) {
        return i == 0 ? 0 : 1 + (i - 1) % n;
    }

    constexpr int numResources = 8;

    std::string name(int i) {
        return "resource" + std::to_string(cycle(i, numResources - 1));
    }

    elem::js::Array steps(int i) {
        return {elem::js::Number(i + 1), elem::js::Number(2 * i + 3), elem::js::Number(3 * i + 7)};
    }

    elem::js::Array events(int i, std::string const& timeKey, double interval) {
        elem::js::Array result;
        for (int k = 0; k < 4; ++k)
            result.push_back(elem::js::Object{{"value", elem::js::Number(4 * i + k + 1)}, {timeKey, k * interval}});
        return result;
    }

    elem::js::Array sampleTriggers(int i) {
        auto const start = 0.001 * (i % 100);
        return {
            elem::js::Object{{"value", 1.0}, {"time", start}},
            elem::js::Object{{"value", 0.0}, {"time", start + 0.05}},
        };
    }

    Graph stereo(std::string kind, elem::js::Object props, Graph children) {
        return elem::lib::unpack(node(std::move(kind), std::move(props), std::move(children)), numChannels);
    }

    struct Scenario {
        std::string name;

        // Makes the graph for the i-th update
        std::function<Graph(int i)> graph;
    };

    void PrintTo(Scenario const& scenario, std::ostream* os) {
        *os << scenario.name;
    }

    std::vector<Scenario> scenarios() {
        std::vector<Scenario> result {
            {"NewNodes", [](int i) -> Graph {
                return {node("mul", {}, {phasor(220), constant("gain" + std::to_string(i), 0.01 * (i + 1))})};
            }},
            {"Seq", [](int i) -> Graph {
                return {node("seq", {{"key", "n"}, {"seq", steps(i)}, {"loop", true}, {"hold", true}}, {clock()})};
            }},
            {"Seq2", [](int i) -> Graph {
                return {node("seq2", {{"key", "n"}, {"seq", steps(i)}, {"loop", true}, {"hold", true}}, {clock()})};
            }},
            {"SparSeqSequence", [](int i) -> Graph {
                return {node("sparseq", {{"key", "n"}, {"seq", events(i, "tickTime", 1)}, {"loop", elem::js::Array{0.0, 4.0}}}, {clock()})};
            }},
            {"SparSeqLoopPoints", [](int i) -> Graph {
                return {node("sparseq", {{"key", "n"}, {"seq", events(0, "tickTime", 1)}, {"loop", elem::js::Array{0.0, elem::js::Number(4 - cycle(i, 3))}}}, {clock()})};
            }},
            // The sequence changes less often than the loop points, so the newest sequence
            // isn't always in the last update
            {"SparSeqBoth", [](int i) -> Graph {
                return {node("sparseq", {{"key", "n"}, {"seq", events(i / 3, "tickTime", 1)}, {"loop", elem::js::Array{0.0, elem::js::Number(2 + i % 3)}}}, {clock()})};
            }},
            {"SparSeq2", [](int i) -> Graph {
                return {node("sparseq2", {{"key", "n"}, {"seq", events(i, "time", 0.002)}}, {phasor(100)})};
            }},
            {"Delay", [](int i) -> Graph {
                return {node("delay", {{"key", "n"}, {"size", elem::js::Number(1000 + i)}}, {constant("length", 200), constant("feedback", 0.5), phasor(220)})};
            }},
            {"SampleDelay", [](int i) -> Graph {
                return {node("sdelay", {{"key", "n"}, {"size", elem::js::Number(100 + i)}}, {phasor(220)})};
            }},
            {"Table", [](int i) -> Graph {
                return {node("table", {{"key", "n"}, {"path", name(i)}}, {phasor(220)})};
            }},
            {"Sample", [](int i) -> Graph {
                return {node("sample", {{"key", "n"}, {"path", name(i)}, {"mode", "loop"}}, {clock(), constant("rate", 1)})};
            }},
            {"Taps", [](int i) -> Graph {
                auto const fedBack = node("mul", {}, {constant("feedback", 0.4), node("tapIn", {{"key", "in"}, {"name", name(i)}})});
                return {node("tapOut", {{"key", "out"}, {"name", name(i)}}, {node("add", {}, {phasor(110), fedBack})})};
            }},
            {"McTable", [](int i) {
                return stereo("mc.table", {{"key", "n"}, {"path", name(i)}}, {phasor(220)});
            }},
            {"McSample", [](int i) {
                return stereo("mc.sample", {{"key", "n"}, {"path", name(i)}, {"mode", "loop"}}, {clock()});
            }},
        };

        for (std::string const kind : {"sampleseq", "sampleseq2", "mc.sampleseq", "mc.sampleseq2"}) {
            auto const isStereo = kind.rfind("mc.", 0) == 0;
            auto const title = (isStereo ? "McSampleSeq" : "SampleSeq") + std::string(kind.back() == '2' ? "2" : "");

            auto const make = [=](int pathIndex, int seqIndex) -> Graph {
                elem::js::Object props {{"key", "n"}, {"path", name(pathIndex)}, {"seq", sampleTriggers(seqIndex)}, {"duration", 0.1}};
                return isStereo ? stereo(kind, props, {time()}) : Graph{node(kind, props, {time()})};
            };

            result.push_back({title + "Path", [=](int i) { return make(i, 0); }});
            result.push_back({title + "Sequence", [=](int i) { return make(0, i); }});
        }

        return result;
    }

    struct Host {
        std::shared_ptr<elem::Runtime<float>> runtime = std::make_shared<elem::Runtime<float>>(44100.0, blockSize);
        elem::Renderer<float> renderer {runtime};

        Host() {
            for (int i = 0; i < numResources; ++i) {
                std::vector<float> left(resourceLength);
                std::vector<float> right(resourceLength);

                for (int s = 0; s < resourceLength; ++s) {
                    left[s] = 0.1f * (i + 1) + 0.0001f * s;
                    right[s] = -left[s];
                }

                float* channels[] {left.data(), right.data()};
                runtime->addSharedResource(name(i), std::make_unique<elem::AudioBufferResource>(channels, numChannels, resourceLength));
            }
        }

        void render(Graph const& graph) {
            ASSERT_EQ(renderer.renderGraph(graph).result, elem::ReturnCode::Ok());
        }

        std::vector<float> process(int numBlocks) {
            std::vector<float> output;

            for (int b = 0; b < numBlocks; ++b) {
                std::vector<float> left(blockSize);
                std::vector<float> right(blockSize);
                float* channels[] {left.data(), right.data()};

                runtime->process(nullptr, 0, channels, numChannels, blockSize, nullptr);
                output.insert(output.end(), left.begin(), left.end());
                output.insert(output.end(), right.begin(), right.end());
            }

            return output;
        }
    };

    class PausedRuntimeTests : public testing::TestWithParam<Scenario> {
    protected:
        // Checks that many updates while paused sound the same as only the last of them
        void expectNewestUpdateIsUsed(bool wasPlaying) {
            auto const& graph = GetParam().graph;

            // The 32 slot queue these handoffs once used lost the newest value at multiples of its size
            for (int const count : {1, 2, 15, 31, 32, 33, 47, 63, 64, 65, 96, 128}) {
                SCOPED_TRACE(std::to_string(count) + " updates");
                Host many;
                Host once;

                if (wasPlaying) {
                    for (auto* host : {&many, &once}) {
                        host->render(graph(0));
                        host->process(20);
                    }
                }

                for (int i = 1; i <= count; ++i)
                    many.render(graph(i));

                once.render(graph(count));

                // Skip the crossfade from the graph that was playing before
                many.process(3);
                once.process(3);

                auto const actual = many.process(60);
                auto const expected = once.process(60);

                float peak = 0;
                float largestDifference = 0;

                for (size_t i = 0; i < expected.size(); ++i) {
                    ASSERT_TRUE(std::isfinite(actual[i]));
                    peak = std::max(peak, std::abs(expected[i]));
                    largestDifference = std::max(largestDifference, std::abs(actual[i] - expected[i]));
                }

                EXPECT_GT(peak, 0.0f) << "The scenario is silent, so it checks nothing";
                EXPECT_LT(largestDifference, 1e-4f);
            }
        }
    };
}

TEST_P(PausedRuntimeTests, NewestUpdateIsUsedByNodesThatWerePlaying) {
    expectNewestUpdateIsUsed(true);
}

TEST_P(PausedRuntimeTests, NewestUpdateIsUsedByNodesCreatedWhilePaused) {
    expectNewestUpdateIsUsed(false);
}

INSTANTIATE_TEST_SUITE_P(Nodes, PausedRuntimeTests, testing::ValuesIn(scenarios()), [](auto const& info) {
    return info.param.name;
});

TEST(LatestValueTests, StartsEmpty) {
    elem::LatestValue<int> latest;
    int value = 7;

    EXPECT_EQ(latest.size(), 0u);
    EXPECT_FALSE(latest.pop(value));
    EXPECT_EQ(value, 7);
}

TEST(LatestValueTests, HoldsOnlyTheNewestValue) {
    for (int const count : {1, 2, 3, 4, 31, 32, 33, 64}) {
        elem::LatestValue<int> latest;
        int value = 0;

        for (int i = 1; i <= count; ++i) {
            int next = i;
            latest.push(std::move(next));
        }

        EXPECT_EQ(latest.size(), 1u);
        EXPECT_TRUE(latest.pop(value));
        EXPECT_EQ(value, count);
        EXPECT_FALSE(latest.pop(value));
    }
}

TEST(LatestValueTests, ReleasesReplacedValues) {
    elem::LatestValue<std::shared_ptr<int>> latest;
    auto first = std::make_shared<int>(1);
    std::weak_ptr<int> const watched = first;

    latest.push(std::move(first));
    EXPECT_FALSE(watched.expired());

    latest.push(std::make_shared<int>(2));
    EXPECT_TRUE(watched.expired());
}

TEST(LatestValueTests, ReaderSeesValuesInOrderAcrossThreads) {
    constexpr int last = 200000;
    elem::LatestValue<std::shared_ptr<int>> latest;

    std::thread writer([&] {
        for (int i = 1; i <= last; ++i)
            latest.push(std::make_shared<int>(i));
    });

    int previous = 0;
    int numInvalid = 0;
    std::shared_ptr<int> value;

    while (previous < last) {
        if (!latest.pop(value)) {
            std::this_thread::yield();
            continue;
        }

        if (value == nullptr || *value <= previous) {
            ++numInvalid;
            break;
        }

        previous = *value;
    }

    writer.join();
    EXPECT_EQ(numInvalid, 0);
}
