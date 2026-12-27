#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <limits>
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

    Node port(std::string name, Node x) {
        return elem::lib::port({name}, std::move(x));
    }

    Node add(std::vector<elem::lib::ElemNode> xs) {
        return elem::lib::add(std::move(xs));
    }

    // Steps through 1 to 8 on each rising edge of the clock
    Node sequence(Node clock, Node reset = node("const", {{"value", 0.0}})) {
        elem::js::Array steps;
        for (int i = 1; i <= 8; ++i)
            steps.push_back(elem::js::Number(i));

        return node("seq2", {{"seq", steps}, {"hold", true}}, {std::move(clock), std::move(reset)});
    }

    elem::js::Array setInputs(double id, std::vector<std::pair<double, double>> const& inputs) {
        elem::js::Array list;
        for (auto const& [child, channel] : inputs) {
            elem::js::Array input;
            input.emplace_back(child);
            input.emplace_back(channel);
            list.emplace_back(std::move(input));
        }

        elem::js::Array instruction;
        instruction.emplace_back(6.0);
        instruction.emplace_back(id);
        instruction.emplace_back(std::move(list));
        return instruction;
    }

    Node smoothPort(Node x, double smoothMs) {
        return elem::lib::port({std::string("p"), smoothMs}, std::move(x));
    }

    float largestStep(std::vector<float> const& xs) {
        float result = 0;
        for (size_t i = 1; i < xs.size(); ++i)
            result = std::max(result, std::abs(xs[i] - xs[i - 1]));
        return result;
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

        // The runtime sets this once for each render sequence that the node is in
        int setProperty(std::string const& key, elem::js::Value const& val) override {
            if (key == "_internal:numChildren")
                ++numSequences;

            return elem::GraphNode<FloatType>::setProperty(key, val);
        }

        void process(elem::BlockContext<FloatType> const& ctx) override {
            auto const name = this->template getPropertyWithDefault<elem::js::String>("name", "");
            recordings[name].assign(ctx.inputData[0], ctx.inputData[0] + ctx.numSamples);
            std::copy_n(ctx.inputData[0], ctx.numSamples, ctx.outputData[0]);
        }

        Recordings<FloatType>& recordings;
        int numSequences = 0;
    };

    // How many nodes of the given kind the runtime is holding
    template <typename FloatType>
    int countNodes(elem::Runtime<FloatType>& runtime, std::string const& kind) {
        int count = 0;
        for (auto const& [id, entry] : runtime.snapshot())
            count += entry.getObject().at("kind").toString() == kind;
        return count;
    }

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

        void process(Signal<FloatType> const& in0 = constant(FloatType(0)), Signal<FloatType> const& in1 = constant(FloatType(0))) {
            FloatType const* inputs[numInputs] {in0.data(), in1.data()};
            FloatType* outputs[numOutputs];

            recorded.clear();
            output.assign(numOutputs, constant(FloatType(0)));
            for (int i = 0; i < numOutputs; ++i)
                outputs[i] = output[i].data();

            runtime->process(inputs, numInputs, outputs, numOutputs, blockSize, nullptr);
        }

        void settle() {
            for (int i = 0; i < settleBlocks; ++i)
                process();
        }
    };
}

TEST(PortTests, PassesItsInputThroughInTheSameBlock) {
    Host<> host;
    host.render({probe("read", port("p", input(0)))});

    for (int i = 0; i < 5; ++i) {
        host.process(ramp(i));
        EXPECT_EQ(host.recorded["read"], ramp(i)) << "block " << i;
    }
}

TEST(PortTests, KeepsTheRuntimesPrecision) {
    Host<double> host;
    host.render({probe("read", port("p", input(0)))});

    host.process(ramp<double>(0));
    EXPECT_EQ(host.recorded["read"], ramp<double>(0));
}

TEST(PortTests, HashDependsOnlyOnTheName) {
    EXPECT_EQ(port("p", input(0))->hash, port("p", input(1))->hash);
    EXPECT_NE(port("p", input(0))->hash, port("q", input(0))->hash);
}

TEST(PortTests, StateSurvivesNewInputs) {
    Host<> host;
    auto const graph = [](int clock, int reset) -> Graph {
        // The accum adds up the steps, so it shows whether nodes further along keep their state
        auto const step = probe("step", sequence(port("clock", input(clock)), port("reset", input(reset))));
        return {probe("total", node("accum", {}, {step, node("const", {{"value", 0.0}})}))};
    };
    auto const last = [&](std::string name) { return host.recorded[name].back(); };

    host.render(graph(0, 1));
    host.process(pulse());
    host.process(pulse());
    host.process(pulse());

    auto const step = last("step");
    auto const total = last("total");
    ASSERT_GT(step, 1.0f);

    // Swaps both inputs at once, and both are already known to the runtime
    auto const stats = host.renderer.renderGraph(graph(1, 0));
    EXPECT_EQ(stats.result, elem::ReturnCode::Ok());
    EXPECT_EQ(stats.nodesAdded, 0);

    host.process();
    EXPECT_EQ(last("step"), step);
    EXPECT_EQ(last("total"), total + blockSize * step);

    // The new clock moves it on, and the new reset sends it back
    host.process(constant(0.0f), pulse());
    EXPECT_EQ(last("step"), step + 1);
    host.process(pulse(), constant(0.0f));
    host.process(constant(0.0f), pulse());
    EXPECT_LT(last("step"), step + 1);
}

TEST(PortTests, FollowsTheOutputChannelOfItsInput) {
    Host<> host;
    host.runtime->registerNodeType("stereo", [](elem::NodeId id, double sampleRate, int size) {
        struct Stereo : elem::GraphNode<float> {
            using elem::GraphNode<float>::GraphNode;
            void process(elem::BlockContext<float> const& ctx) override {
                for (size_t i = 0; i < ctx.numOutputChannels; ++i)
                    std::fill_n(ctx.outputData[i], ctx.numSamples, float(i + 1));
            }
        };
        return std::make_shared<Stereo>(id, sampleRate, size);
    });

    auto const channels = elem::lib::unpack(node("stereo", {}), 2);

    for (int i : {0, 1, 0}) {
        host.render({probe("read", port("p", channels[i]))});
        host.process();
        EXPECT_EQ(host.recorded["read"], constant(float(i + 1)));
    }
}

TEST(PortTests, NestedAndSharedPortsFollowTheirInputs) {
    Host<> host;
    auto const graph = [](Node source, double gain) -> Graph {
        auto const inner = port("inner", std::move(source));
        auto const outer = port("outer", elem::lib::mul({gain, inner}));
        return {probe("outer", outer), add({probe("inner", inner), outer})};
    };

    host.render(graph(input(0), 2));
    host.process(constant(1.0f), constant(5.0f));
    EXPECT_EQ(host.recorded["outer"], constant(2.0f));

    host.render(graph(input(1), 3));
    host.process(constant(1.0f), constant(5.0f));
    EXPECT_EQ(host.recorded["inner"], constant(5.0f));
    EXPECT_EQ(host.recorded["outer"], constant(15.0f));

    // A port can also move from after another port to before it
    host.render({probe("read", port("inner", elem::lib::mul({2.0, port("outer", input(0))})))});
    host.process(constant(1.0f), constant(5.0f));
    EXPECT_EQ(host.recorded["read"], constant(2.0f));
}

TEST(PortTests, OnlyRebuildsWhenAnInputChanges) {
    Host<> host;
    auto const graph = [](int channel) -> Graph { return {probe("read", port("p", input(channel)))}; };
    auto const numSequences = [&] {
        auto const* found = host.runtime->findNode(graph(0).front()->hash);
        return dynamic_cast<ProbeNode<float> const&>(*found).numSequences;
    };

    host.render(graph(0));
    EXPECT_EQ(numSequences(), 1);
    host.render(graph(0));
    EXPECT_EQ(numSequences(), 1);
    host.render(graph(1));
    EXPECT_EQ(numSequences(), 2);
}

TEST(PortTests, OldInputsAndFinishedRootsAreCollected) {
    Host<> host;
    auto const graph = [](Node source) -> Graph { return {probe("read", port("p", std::move(source)))}; };

    host.render({node("sin", {}, {input(1)})});
    host.settle();
    host.render(graph(node("cos", {}, {input(0)})));
    host.settle();

    // The active roots don't change here
    host.render(graph(input(0)));
    host.process();
    host.runtime->gc();
    EXPECT_EQ(countNodes(*host.runtime, "root"), 1);
    EXPECT_EQ(countNodes(*host.runtime, "sin"), 0);
    EXPECT_EQ(countNodes(*host.runtime, "cos"), 0);
    EXPECT_EQ(countNodes(*host.runtime, "in"), 1);

    host.process(ramp(0));
    EXPECT_EQ(host.recorded["read"], ramp(0));

    // An input can come back after it was collected
    host.render(graph(node("cos", {}, {input(0)})));
    host.process();
    EXPECT_EQ(host.recorded["read"], constant(1.0f));
}

TEST(PortTests, CollectingBeforeTheNewSequenceRunsKeepsTheOldInput) {
    Host<> host;
    auto const graph = [](int channel) -> Graph { return {probe("read", port("p", input(channel)))}; };

    host.render(graph(0));
    host.process();

    for (int i = 0; i < 6; ++i) {
        host.render(graph((i + 1) % 2));
        host.runtime->gc();
        if (i % 2 == 0) {
            host.process(constant(1.0f), constant(2.0f));
            EXPECT_EQ(host.recorded["read"], constant(2.0f));
        }
    }
}

TEST(PortTests, AnInputThatNeverPlayedCanBeCollected) {
    auto const graph = [](Node source) -> Graph { return {probe("read", port("outer", std::move(source)))}; };

    // The collected input can be replaced, or come back
    for (auto const& next : {elem::lib::mul({-1.0, input(0)}), input(1)}) {
        Host<> host;
        host.render(graph(port("inner", input(0))));
        host.process();

        // No audio is processed between these, so the runtime is still using the inner port
        // with its first input when its second one is collected
        host.render(graph(port("inner", input(1))));
        for (int i = 0; i < 4; ++i)
            host.render(graph(node("const", {{"value", double(i)}})));

        host.runtime->gc();
        ASSERT_EQ(countNodes(*host.runtime, "port"), 2);
        ASSERT_EQ(countNodes(*host.runtime, "in"), 1);

        host.render(graph(port("inner", next)));
        host.process(ramp(0), ramp(0, -1.0f));
        EXPECT_EQ(host.recorded["read"], ramp(0, -1.0f));
    }
}

TEST(PortTests, RejectsPortsWithTheSameNameAndDifferentInputs) {
    Host<> host;
    host.render({probe("read", port("p", input(0)))});
    host.settle();

    std::vector<Graph> const conflicts {
        {add({port("p", input(0)), port("p", input(1))})},
        {port("p", input(0)), port("p", input(1))},
        // Each of these would feed the port to itself
        {port("p", port("p", input(0)))},
        {port("p", elem::lib::mul({0.5, port("p", input(0))}))},
        {port("p", port("q", port("p", input(0))))},
        // The parents of these ports hash the same, however many there are
        {add({node("sin", {}, {port("p", input(0))}), node("sin", {}, {port("p", input(1))})})},
        {port("q", node("sin", {}, {port("p", input(0))})), port("q", node("sin", {}, {port("p", input(1))}))},
    };

    for (size_t i = 0; i < conflicts.size(); ++i) {
        EXPECT_EQ(host.renderer.renderGraph(conflicts[i]).result, elem::ReturnCode::DuplicatePort()) << "graph " << i;

        // The current graph keeps playing
        host.process(ramp(int(i)));
        EXPECT_EQ(host.output[0], ramp(int(i))) << "graph " << i;
    }

    // The same port can still be written out more than once
    host.render({add({port("p", input(1)), port("p", input(1))})});
}

TEST(PortTests, ANewInputDoesNotInterruptACapture) {
    Host<> host;
    auto const graph = [](int channel) -> Graph {
        return {
            port("p", input(channel)),
            node("mc.capture", {{"name", "c"}}, {input(0), input(1)}),
        };
    };
    size_t numCaptured = 0;
    auto const countSamples = [&](std::string const& type, elem::js::Value const& event) {
        if (type == "mc.capture")
            numCaptured += event.getObject().at("data").getArray().at(0).getFloat32Array().size();
    };

    host.render(graph(0));
    host.process(constant(1.0f), constant(2.0f));
    host.render(graph(1));
    host.process(constant(1.0f), constant(2.0f));

    // The gate falls, which ends the capture
    host.process();
    host.runtime->processQueuedEvents(countSamples);
    EXPECT_EQ(numCaptured, size_t(2 * blockSize));
}

TEST(PortTests, AFailedBatchDoesNotChangeInputs) {
    Host<> host;
    auto const playing = probe("read", port("p", input(0)));
    host.render({playing});
    host.process();

    auto const portId = double(playing->children.front()->hash);
    auto const other = input(1);
    auto const otherId = double(other->hash);

    // The last instruction fails, before the commit
    EXPECT_EQ(host.runtime->applyInstructions({
        elem::js::Array{0.0, otherId, "in"},
        setInputs(portId, {{otherId, 0.0}}),
        elem::js::Array{3.0, 12345.0, "name", "x"},
    }), elem::ReturnCode::NodeNotFound());

    // Neither this commit nor a new sequence picks up the abandoned input
    EXPECT_EQ(host.runtime->applyInstructions(elem::js::Array(1, elem::js::Array{5.0})), elem::ReturnCode::Ok());
    host.runtime->gc();
    host.render({playing, input(0)});
    host.process(ramp(0), ramp(0, -1.0f));
    EXPECT_EQ(host.recorded["read"], ramp(0));
}

TEST(PortTests, ANewNodeKeepsItsInputsWhenTheBatchFails) {
    Host<> host;
    auto const read = probe("read", input(0));
    auto const readId = double(read->hash);
    auto const inputId = double(read->children.front()->hash);

    EXPECT_EQ(host.runtime->applyInstructions({
        elem::js::Array{0.0, readId, "probe"},
        elem::js::Array{0.0, inputId, "in"},
        setInputs(readId, {{inputId, 0.0}}),
        elem::js::Array{3.0, readId, "name", "read"},
        elem::js::Array{3.0, 12345.0, "name", "x"},
    }), elem::ReturnCode::NodeNotFound());

    // The renderer sees that the nodes exist, so it doesn't send their inputs again
    host.render({read});
    host.process(ramp(0));
    EXPECT_EQ(host.recorded["read"], ramp(0));
}

TEST(PortTests, SetInputsReplacesAllTheInputsOfAnyNode) {
    Host<> host;
    auto const sum = add({input(0), input(1)});
    auto const sumId = double(sum->hash);
    auto const id0 = double(input(0)->hash);
    auto const id1 = double(input(1)->hash);
    auto const apply = [&](std::vector<std::pair<double, double>> const& inputs) {
        return host.runtime->applyInstructions({setInputs(sumId, inputs), elem::js::Array(1, 5.0)});
    };

    host.render({probe("read", sum)});
    host.process(constant(1.0f), constant(10.0f));
    EXPECT_EQ(host.recorded["read"], constant(11.0f));

    // The same input can be used more than once
    EXPECT_EQ(apply({{id1, 0}, {id0, 0}, {id1, 0}}), elem::ReturnCode::Ok());
    host.process(constant(1.0f), constant(10.0f));
    EXPECT_EQ(host.recorded["read"], constant(21.0f));

    EXPECT_EQ(apply({{id0, 0}}), elem::ReturnCode::Ok());
    host.process(constant(1.0f), constant(10.0f));
    EXPECT_EQ(host.recorded["read"], constant(1.0f));

    // Nothing refers to the second input any more
    host.runtime->gc();
    EXPECT_EQ(countNodes(*host.runtime, "in"), 1);
    EXPECT_EQ(apply({{id1, 0}}), elem::ReturnCode::NodeNotFound());
}

TEST(PortTests, RejectsMalformedAndUnknownInstructions) {
    Host<> host;
    host.render({input(0)});
    auto const id = double(input(0)->hash);

    for (auto const& instruction : {
        elem::js::Array{6.0, id, id},
        elem::js::Array{6.0, id, elem::js::Array{id, 0.0}},
        // This was APPEND_CHILD
        elem::js::Array{2.0, id, id, 0.0},
    }) {
        EXPECT_EQ(host.runtime->applyInstructions(elem::js::Array(1, instruction)), elem::ReturnCode::InvalidInstructionFormat());
    }
}

TEST(PortTests, SmoothingEasesFromTheOldInputToTheNewOne) {
    Host<> host;
    std::vector<float> heard;
    auto const run = [&](int channel, double smoothMs, int blocks) {
        host.render({probe("read", smoothPort(input(channel), smoothMs))});
        for (int i = 0; i < blocks; ++i) {
            host.process(constant(1.0f), constant(-3.0f));
            heard.insert(heard.end(), host.recorded["read"].begin(), host.recorded["read"].end());
        }
    };

    // The first input doesn't ease in
    run(0, 5, 2);
    EXPECT_EQ(heard, Signal<float>(2 * blockSize, 1.0f));

    // 5ms is 220 samples, which is more than 3 blocks
    run(1, 5, 5);
    EXPECT_LE(largestStep(heard), 4.0f / 220 + 1e-4f);
    EXPECT_GT(heard[2 * blockSize + 100], -3.0f);
    EXPECT_EQ(host.recorded["read"], constant(-3.0f));

    // It can turn around partway, and rendering the same input again doesn't restart it
    run(0, 5, 1);
    run(1, 5, 1);
    run(1, 5, 4);
    EXPECT_LE(largestStep(heard), 4.0f / 220 + 1e-4f);
    EXPECT_EQ(host.recorded["read"], constant(-3.0f));

    // The port stays the same node when only the time changes, and 0 turns it off
    EXPECT_EQ(host.renderer.renderGraph({probe("read", smoothPort(input(1), 0))}).nodesAdded, 0);
    run(0, 0, 1);
    EXPECT_EQ(host.recorded["read"], constant(1.0f));
}

TEST(PortTests, SmoothingFollowsAMovingInput) {
    Host<> host;
    host.render({probe("read", smoothPort(input(0), 1))});
    host.process(constant(0.5f));
    host.render({probe("read", smoothPort(input(1), 1))});

    // 1ms is 45 samples, and after that the signal is untouched
    host.process(constant(0.5f), ramp(0));
    auto const read = host.recorded["read"];
    EXPECT_FLOAT_EQ(read.front(), 0.5f);
    EXPECT_TRUE(std::equal(read.begin() + 46, read.end(), ramp(0).begin() + 46));
}

TEST(PortTests, SmoothingSkipsInvalidValues) {
    for (float const bad : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()}) {
        Host<> host;
        host.render({probe("read", smoothPort(input(0), 5))});
        host.process(constant(bad));
        host.render({probe("read", smoothPort(input(1), 5))});
        host.process(constant(bad), ramp(0));
        EXPECT_EQ(host.recorded["read"], ramp(0));
    }

    Host<> host;
    EXPECT_EQ(host.renderer.renderGraph({smoothPort(input(0), -1)}).result, elem::ReturnCode::InvalidPropertyValue());
}
