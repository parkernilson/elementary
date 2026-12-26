#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "elem/Renderer.h"
#include "elem/Runtime.h"
#include "elem/lib/Core.h"
#include "elem/lib/Math.h"

// These tests run graphs through the runtime and record the signals at "probe" nodes, which
// sit inside the graph and so aren't affected by the fades that the root nodes apply.

namespace {
    using Node = std::shared_ptr<elem::NodeRepr>;
    using Graph = std::vector<Node>;

    constexpr int blockSize = 64;
    constexpr int numInputs = 2;
    constexpr int numOutputs = 3;

    // More than enough blocks for the default 20ms fades
    constexpr int settleBlocks = 40;

    Node node(std::string kind, elem::js::Object props, Graph children = {}) {
        return elem::NodeRepr::createNode(std::move(kind), std::move(props), std::move(children));
    }

    // One of the signals passed to Host::process
    Node input(int channel) {
        return node("in", {{"channel", elem::js::Number(channel)}});
    }

    Node probe(std::string name, Node x) {
        return node("probe", {{"name", name}}, {std::move(x)});
    }

    Node pipeIn(std::string name) {
        return elem::lib::pipeIn({{}, name});
    }

    Node pipeOut(std::string name, Node x) {
        return elem::lib::pipeOut({{}, name}, std::move(x));
    }

    Node tapIn(std::string name) {
        return elem::lib::tapIn({{}, name});
    }

    Node tapOut(std::string name, Node x) {
        return elem::lib::tapOut({{}, name}, std::move(x));
    }

    Node add(std::vector<elem::lib::ElemNode> xs) {
        return elem::lib::add(std::move(xs));
    }

    // Steps through 1 to 8 on each rising edge of the clock
    Node sequence(Node clock) {
        elem::js::Array steps;
        for (int i = 1; i <= 8; ++i)
            steps.push_back(elem::js::Number(i));

        return node("seq2", {{"seq", steps}, {"hold", true}}, {std::move(clock)});
    }

    template <typename FloatType>
    using Signal = std::vector<FloatType>;

    template <typename FloatType>
    Signal<FloatType> constant(FloatType value) {
        return Signal<FloatType>(blockSize, value);
    }

    // A block in which every sample differs from every other in any block
    template <typename FloatType = float>
    Signal<FloatType> ramp(int block, FloatType sign = 1) {
        Signal<FloatType> result(blockSize);
        for (int i = 0; i < blockSize; ++i)
            result[i] = sign * FloatType(1 + block * blockSize + i) / FloatType(3);
        return result;
    }

    Signal<float> pulse() {
        auto result = constant(0.0f);
        result[blockSize / 2] = 1;
        return result;
    }

    template <typename FloatType>
    using Recordings = std::map<std::string, Signal<FloatType>>;

    template <typename FloatType>
    struct ProbeNode : public elem::GraphNode<FloatType> {
        ProbeNode(elem::NodeId id, double sampleRate, int size, Recordings<FloatType>& r)
            : elem::GraphNode<FloatType>(id, sampleRate, size), recordings(r) {}

        void process(elem::BlockContext<FloatType> const& ctx) override {
            auto const name = this->template getPropertyWithDefault<elem::js::String>("name", "");
            recordings[name].assign(ctx.inputData[0], ctx.inputData[0] + ctx.numSamples);
            std::copy_n(ctx.inputData[0], ctx.numSamples, ctx.outputData[0]);
        }

        Recordings<FloatType>& recordings;
    };

    template <typename FloatType = float>
    struct Host {
        std::shared_ptr<elem::Runtime<FloatType>> runtime = std::make_shared<elem::Runtime<FloatType>>(44100.0, blockSize);
        elem::Renderer<FloatType> renderer {runtime};

        // What each probe saw in the most recent block
        Recordings<FloatType> recorded;

        // The output channels of the most recent block
        std::vector<Signal<FloatType>> output;

        Host() {
            runtime->registerNodeType("probe", [this](elem::NodeId id, double sampleRate, int size) {
                return std::make_shared<ProbeNode<FloatType>>(id, sampleRate, size, recorded);
            });
        }

        void render(Graph const& graph, elem::RenderOptions options = {}) {
            ASSERT_EQ(renderer.renderGraph(graph, options).result, elem::ReturnCode::Ok());
        }

        void process(Signal<FloatType> const& in0 = constant(FloatType(0)), Signal<FloatType> const& in1 = constant(FloatType(0)), int numHostOutputs = numOutputs) {
            FloatType const* inputs[numInputs] {in0.data(), in1.data()};
            FloatType* outputs[numOutputs];

            recorded.clear();
            output.assign(numOutputs, constant(FloatType(0)));
            for (int i = 0; i < numOutputs; ++i)
                outputs[i] = output[i].data();

            runtime->process(inputs, numInputs, outputs, numHostOutputs, blockSize, nullptr);
        }

        void settle() {
            for (int i = 0; i < settleBlocks; ++i)
                process();
        }
    };
}

TEST(PipeTests, PipeInReadsTheSameBlock) {
    Host<> host;
    host.render({add({pipeOut("p", input(0)), probe("read", pipeIn("p"))})});

    for (int i = 0; i < 5; ++i) {
        host.process(ramp(i));
        EXPECT_EQ(host.recorded["read"], ramp(i)) << "block " << i;
    }
}

TEST(PipeTests, PipeInReadsTheSameBlockWithSeveralRoots) {
    Host<> host;
    auto const write = pipeOut("p", input(0));

    host.render({
        add({write, probe("first", pipeIn("p"))}),
        add({write, probe("second", pipeIn("p"))}),
        add({pipeOut("q", input(1)), probe("third", pipeIn("q"))}),
    });

    for (int i = 0; i < 5; ++i) {
        host.process(ramp(i), ramp(i, -1.0f));
        EXPECT_EQ(host.recorded["first"], ramp(i)) << "block " << i;
        EXPECT_EQ(host.recorded["second"], ramp(i)) << "block " << i;
        EXPECT_EQ(host.recorded["third"], ramp(i, -1.0f)) << "block " << i;
    }
}

TEST(PipeTests, PipeInReadsTheSameBlockWhereverPipeOutIs) {
    auto const write = pipeOut("p", input(0));
    auto const read = probe("read", pipeIn("p"));

    for (auto const& graph : std::vector<Graph>{{add({read, write})}, {read, write}, {write, read}, {read, add({0.0, add({0.0, write})})}}) {
        Host<> host;
        host.render(graph);

        for (int i = 0; i < 5; ++i) {
            host.process(ramp(i));
            EXPECT_EQ(host.recorded["read"], ramp(i)) << "block " << i;
        }
    }
}

TEST(PipeTests, ChainedAndOverlappingPipesReadTheSameBlock) {
    Host<> host;

    // c depends on a and b, and b depends on a, each listed in the opposite order
    host.render({
        probe("c", pipeIn("c")),
        add({pipeOut("c", add({pipeIn("b"), pipeIn("a")})), probe("b", pipeIn("b"))}),
        add({pipeOut("b", elem::lib::mul({2.0, pipeIn("a")})), pipeOut("a", input(0))}),
    });

    for (int i = 1; i < 5; ++i) {
        host.process(constant(float(i)));
        EXPECT_EQ(host.recorded["b"], constant(2.0f * i)) << "block " << i;
        EXPECT_EQ(host.recorded["c"], constant(3.0f * i)) << "block " << i;
    }
}

TEST(PipeTests, KeepsTheRuntimesPrecision) {
    Host<double> host;
    host.render({add({pipeOut("p", input(0)), probe("read", pipeIn("p"))})});

    host.process(ramp<double>(0));
    EXPECT_EQ(host.recorded["read"], ramp<double>(0));
}

TEST(PipeTests, StateAfterPipeInSurvivesANewSource) {
    Host<> host;
    auto const graph = [](int channel) -> Graph {
        return {add({pipeOut("clock", input(channel)), probe("step", sequence(pipeIn("clock")))})};
    };
    auto const step = [&] { return host.recorded["step"].back(); };

    host.render(graph(0));
    host.process(pulse());
    host.process(pulse());
    host.process(pulse());
    auto const before = step();
    ASSERT_GT(before, 1.0f);

    host.render(graph(1));
    host.process();
    EXPECT_EQ(step(), before);

    // The new source is heard at once, on the same sample, and the old one no longer is
    host.process(constant(0.0f), pulse());
    EXPECT_EQ(host.recorded["step"][blockSize / 2 - 1], before);
    EXPECT_EQ(host.recorded["step"][blockSize / 2], before + 1);

    host.process(pulse());
    EXPECT_EQ(step(), before + 1);

    host.settle();
    host.process(constant(0.0f), pulse());
    EXPECT_EQ(step(), before + 2);
    EXPECT_FLOAT_EQ(host.output[0].back(), before + 2);
}

TEST(PipeTests, OldSourceDoesNotReachPipeInDuringTheCrossfade) {
    Host<> host;
    auto const graph = [](int channel) -> Graph {
        return {add({
            pipeOut("p", probe("source" + std::to_string(channel), input(channel))),
            probe("read", pipeIn("p")),
        })};
    };

    host.render(graph(0));
    host.settle();

    host.render(graph(1));
    int numFadingBlocks = 0;

    for (int i = 0; i < settleBlocks; ++i) {
        host.process(ramp(i), ramp(i, -1.0f));
        EXPECT_EQ(host.recorded["read"], ramp(i, -1.0f)) << "block " << i;
        numFadingBlocks += host.recorded.count("source0");
    }

    EXPECT_GT(numFadingBlocks, 1) << "The old source never ran during the fade, so this checks nothing";
    EXPECT_LT(numFadingBlocks, settleBlocks);

    // Switching back reuses the first pipeOut
    host.render(graph(0));
    for (int i = 0; i < settleBlocks; ++i) {
        host.process(ramp(i), ramp(i, -1.0f));
        EXPECT_EQ(host.recorded["read"], ramp(i)) << "block " << i;
    }
}

TEST(PipeTests, PipeOutIsSilent) {
    Host<> host;
    host.render({probe("written", pipeOut("p", input(0)))});

    for (int i = 0; i < settleBlocks; ++i) {
        host.process(ramp(i));
        EXPECT_EQ(host.recorded["written"], constant(0.0f));
        EXPECT_EQ(host.output[0], constant(0.0f));
    }
}

TEST(PipeTests, RejectsPipesThatFormALoop) {
    std::vector<Graph> const loops {
        // Directly
        {pipeOut("p", pipeIn("p"))},
        // Through other nodes, entered from either end
        {add({pipeOut("p", add({input(0), pipeIn("p")})), pipeIn("p")})},
        {add({pipeIn("p"), pipeOut("p", add({input(0), pipeIn("p")}))})},
        // Through another pipe, in another root
        {pipeOut("p", pipeIn("q")), add({pipeIn("p"), pipeOut("q", elem::lib::mul({0.5, pipeIn("p")}))})},
    };

    for (size_t i = 0; i < loops.size(); ++i) {
        SCOPED_TRACE("loop " + std::to_string(i));
        Host<> host;
        host.render({probe("playing", input(0))});
        host.settle();

        // Rendering it again must fail again
        for (int attempt = 0; attempt < 2; ++attempt)
            EXPECT_EQ(host.renderer.renderGraph(loops[i]).result, elem::ReturnCode::PipeLoop());

        // The graph that was playing isn't affected, and doesn't fade out
        for (int b = 0; b < settleBlocks; ++b) {
            host.process(ramp(b));
            EXPECT_EQ(host.output[0], ramp(b));
        }

        // And it's possible to carry on from there
        host.render({probe("playing", input(0))});
        host.render({add({probe("read", pipeIn("p")), pipeOut("p", input(1))})});
        host.process(ramp(0), ramp(1));
        EXPECT_EQ(host.recorded["read"], ramp(1));
    }
}

TEST(PipeTests, RejectsPipeOutsWithTheSameName) {
    Host<> host;
    host.render({probe("playing", input(0))});
    host.settle();

    auto const result = host.renderer.renderGraph({pipeOut("p", input(0)), pipeOut("p", input(1))}).result;
    EXPECT_EQ(result, elem::ReturnCode::DuplicatePipeOut());

    host.process(ramp(0));
    EXPECT_EQ(host.output[0], ramp(0));
}

TEST(PipeTests, RenamingAKeyedPipeUpdatesTheOrder) {
    Host<> host;
    auto const graph = [](std::string name) -> Graph {
        return {add({probe("read", elem::lib::pipeIn({"key", name})), pipeOut("a", input(0)), pipeOut("b", input(1))})};
    };

    host.render(graph("a"));
    host.process(ramp(0), ramp(0, -1.0f));
    EXPECT_EQ(host.recorded["read"], ramp(0));

    // This changes a property only, so the roots stay the same
    EXPECT_EQ(host.renderer.renderGraph(graph("b")).nodesAdded, 0);

    for (int i = 1; i < 5; ++i) {
        host.process(ramp(i), ramp(i, -1.0f));
        EXPECT_EQ(host.recorded["read"], ramp(i, -1.0f)) << "block " << i;
    }
}

TEST(PipeTests, RejectsARenameThatFormsALoop) {
    Host<> host;
    auto const graph = [](std::string name) -> Graph {
        return {add({pipeOut("a", elem::lib::pipeIn({"key", name})), pipeOut("b", input(0)), probe("read", pipeIn("a"))})};
    };

    host.render(graph("b"));
    host.process(ramp(0));
    EXPECT_EQ(host.recorded["read"], ramp(0));

    // It keeps failing for as long as the loop is there
    for (int attempt = 0; attempt < 2; ++attempt)
        EXPECT_EQ(host.renderer.renderGraph(graph("a")).result, elem::ReturnCode::PipeLoop());

    // The rename isn't heard in the graph that is still playing
    host.process(ramp(1));
    EXPECT_EQ(host.recorded["read"], ramp(1));

    host.render(graph("b"));
    host.process(ramp(2));
    EXPECT_EQ(host.recorded["read"], ramp(2));
}

TEST(PipeTests, OldPipeOutStopsRunningAfterItsFade) {
    Host<> host;
    host.render({add({pipeOut("p", probe("source", input(0))), pipeIn("p")})});
    host.settle();

    // The pipeIn stays in use, but that must not keep its old pipeOut running
    host.render({add({0.0, pipeIn("p")})});
    host.settle();
    host.process(ramp(0));
    EXPECT_EQ(host.recorded.count("source"), 0u);
}

TEST(PipeTests, ARejectedGraphDoesNotRenameThePlayingPipes) {
    Host<> host;
    auto const read = [](std::string name) { return probe("read", elem::lib::pipeIn({"key", name})); };

    host.render({add({read("a"), pipeOut("a", input(0)), pipeOut("b", input(1))})});
    host.process(ramp(0), ramp(0, -1.0f));

    auto const rejected = Graph{add({read("b"), pipeOut("b", pipeIn("b"))})};
    EXPECT_EQ(host.renderer.renderGraph(rejected).result, elem::ReturnCode::PipeLoop());

    host.process(ramp(1), ramp(1, -1.0f));
    EXPECT_EQ(host.recorded["read"], ramp(1));
}

TEST(PipeTests, PipedAudioFadesOutWithItsGraph) {
    // The second graph has nothing in common with the first, or reuses the pipe's name
    for (auto const& next : std::vector<Graph>{{input(1)}, {add({pipeOut("p", input(1)), elem::lib::mul({0.0, input(0)})})}}) {
        Host<> piped;
        Host<> direct;

        piped.render({add({pipeOut("p", input(0)), pipeIn("p")})});
        direct.render({add({0.0, input(0)})});

        for (int i = 0; i < 2 * settleBlocks; ++i) {
            if (i == settleBlocks) {
                piped.render(next);
                direct.render(next);
            }

            piped.process(constant(1.0f));
            direct.process(constant(1.0f));
            EXPECT_EQ(piped.output[0], direct.output[0]) << "block " << i;

            if (i == settleBlocks + 1) {
                EXPECT_GT(piped.output[0][0], 0.0f);
                EXPECT_LT(piped.output[0][0], 1.0f);
            }
        }
    }
}

TEST(PipeTests, FadingPipesKeepTheirSourceThroughSeveralUpdates) {
    Host<> host;
    auto const graph = [](int i) -> Graph {
        auto const suffix = std::to_string(i);
        return {add({
            pipeOut("p", elem::lib::mul({double(i), input(0)})),
            probe("read" + suffix, elem::lib::pipeIn({"key" + suffix, std::string("p")})),
        })};
    };

    // Each graph is still fading when the next one arrives
    for (int i = 1; i <= 4; ++i) {
        host.render(graph(i), {20, 200});
        host.process(constant(1.0f));

        for (int k = 1; k <= i; ++k)
            EXPECT_EQ(host.recorded["read" + std::to_string(k)], constant(float(k))) << "after graph " << i;
    }
}

TEST(PipeTests, PipeInIsSilentWhenItReturnsWithoutItsPipeOut) {
    Host<> host;
    auto const write = pipeOut("p", input(0));
    auto const read = probe("read", pipeIn("p"));

    for (auto const& graph : std::vector<Graph>{{add({write, read})}, {write}, {add({0.0, 0.0})}}) {
        host.render(graph);
        for (int i = 0; i < settleBlocks; ++i)
            host.process(constant(5.0f));
    }

    host.render({read});
    host.process(constant(5.0f));
    EXPECT_EQ(host.recorded["read"], constant(0.0f));
}

TEST(PipeTests, RootsWithoutAnOutputDoNotTakeNodesFromOtherRoots) {
    // The order of roots once depended on their hashes, so try several
    for (int i = 0; i < 20; ++i) {
        Host<> host;
        auto const name = "p" + std::to_string(i);
        auto const source = elem::lib::mul({1.0, input(0)});
        host.render({add({source, pipeOut(name, source)}), pipeIn(name), add({0.0, pipeIn(name)})});

        for (int b = 0; b < settleBlocks; ++b)
            host.process(constant(1.0f), constant(0.0f), 1);

        EXPECT_EQ(host.output[0], constant(1.0f)) << name;
    }
}

TEST(PipeTests, PipeInHandlesChangingBlockSizes) {
    Host<> host;
    host.render({add({probe("read", pipeIn("p")), pipeOut("p", input(0))})});

    float value = 1;
    for (size_t const numSamples : {64, 32, 64, 16, 64}) {
        auto const in = constant(value);
        float const* inputs[numInputs] {in.data(), in.data()};
        std::vector<Signal<float>> out(numOutputs, constant(0.0f));
        float* outputs[numOutputs] {out[0].data(), out[1].data(), out[2].data()};

        host.runtime->process(inputs, numInputs, outputs, numOutputs, numSamples, nullptr);
        EXPECT_EQ(host.recorded["read"], Signal<float>(numSamples, value));
        ++value;
    }
}

TEST(PipeTests, PipesInUseSurviveGarbageCollection) {
    Host<> host;
    auto const graph = Graph{add({pipeOut("p", input(0)), probe("read", pipeIn("p"))})};
    host.render(graph);
    host.process(ramp(0));

    EXPECT_TRUE(host.runtime->gc().empty());
    EXPECT_EQ(host.renderer.renderGraph(graph).nodesAdded, 0);

    host.process(ramp(1));
    EXPECT_EQ(host.recorded["read"], ramp(1));
}

TEST(PipeTests, PipeInReadsTheSameBlockInALoopCutByATap) {
    Host<> host;
    auto const fedBack = elem::lib::mul({0.5, tapIn("loop")});
    host.render({add({
        pipeOut("p", probe("source", add({input(0), fedBack}))),
        tapOut("loop", probe("read", pipeIn("p"))),
    })});

    auto expected = constant(0.0f);
    for (int i = 0; i < 20; ++i) {
        auto const in = ramp(i);
        host.process(in);

        for (int s = 0; s < blockSize; ++s) {
            expected[s] = in[s] + 0.5f * expected[s];
            EXPECT_FLOAT_EQ(host.recorded["source"][s], expected[s]);
        }

        EXPECT_EQ(host.recorded["read"], host.recorded["source"]) << "block " << i;
    }
}

TEST(PipeTests, PipeInIsSilentOncePipeOutIsGone) {
    Host<> host;
    host.render({add({pipeOut("p", input(0)), probe("read", pipeIn("p"))})});
    host.settle();
    host.process(ramp(0));
    ASSERT_EQ(host.recorded["read"], ramp(0));

    host.render({probe("read", pipeIn("p"))});
    for (int i = 0; i < settleBlocks; ++i) {
        host.process(ramp(i));
        EXPECT_EQ(host.recorded["read"], constant(0.0f)) << "block " << i;
    }

    // A pipeIn that is only created now doesn't pick up what was left behind either
    host.render({probe("late", elem::lib::pipeIn({"new", std::string("p")}))});
    host.process(ramp(0));
    EXPECT_EQ(host.recorded["late"], constant(0.0f));

    // And a new pipeOut is heard again
    host.runtime->gc();
    host.runtime->pruneSharedResources();
    host.render({add({pipeOut("p", input(1)), probe("read", pipeIn("p"))})});
    host.process(ramp(0), ramp(1));
    EXPECT_EQ(host.recorded["read"], ramp(1));
}

TEST(PipeTests, DifferentNamesDoNotMix) {
    Host<> host;
    host.render({add({
        pipeOut("a", input(0)),
        pipeOut("b", input(1)),
        probe("a", pipeIn("a")),
        probe("b", pipeIn("b")),
        probe("c", pipeIn("c")),
    })});

    host.process(ramp(0), ramp(1));
    EXPECT_EQ(host.recorded["a"], ramp(0));
    EXPECT_EQ(host.recorded["b"], ramp(1));
    EXPECT_EQ(host.recorded["c"], constant(0.0f));
}

TEST(PipeTests, APipeAndATapWithTheSameNameDoNotMix) {
    Host<> host;
    host.render({add({
        pipeOut("same", input(0)),
        tapOut("same", input(1)),
        probe("pipe", pipeIn("same")),
        probe("tap", tapIn("same")),
    })});

    host.process(ramp(0), ramp(0, -1.0f));
    EXPECT_EQ(host.recorded["pipe"], ramp(0));
    EXPECT_EQ(host.recorded["tap"], constant(0.0f));

    host.process(ramp(1), ramp(1, -1.0f));
    EXPECT_EQ(host.recorded["pipe"], ramp(1));
    EXPECT_EQ(host.recorded["tap"], ramp(0, -1.0f));
}
