#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "../AudioBufferResource.h"
#include "../GraphNode.h"
#include "../LatestValue.h"

#include "helpers/RefCountedPool.h"
#include "helpers/BufferUtils.h"


namespace elem
{

    // A special graph node type for receiving feedback from within the graph.
    //
    // Will attempt to feed input from a shared mutable resource to its output. If
    // no resource is found by the given name, will emit silence.
    template <typename FloatType>
    struct TapInNode : public GraphNode<FloatType> {
        using GraphNode<FloatType>::GraphNode;

        int setProperty(std::string const& key, js::Value const& val, SharedResourceMap& resources) override
        {
            if (key == "name") {
                if (!val.isString())
                    return ReturnCode::InvalidPropertyType();

                auto ref = resources.getTapResource((js::String) val, [=]() {
                    return std::make_shared<AudioBufferResource>(1, GraphNode<FloatType>::getBlockSize());
                });

                bufferQueue.push(std::move(ref));
            }

            return GraphNode<FloatType>::setProperty(key, val);
        }

        void process (BlockContext<FloatType> const& ctx) override {
            auto* outputData = ctx.outputData[0];
            auto numSamples = ctx.numSamples;

            while (bufferQueue.size() > 0) {
                bufferQueue.pop(activeBuffer);
            }

            if (!activeBuffer)
                return (void) std::fill_n(outputData, numSamples, FloatType(0));

            auto bufferView = activeBuffer->getChannelData(0);
            elem::util::copy_cast_n(bufferView.data(), numSamples, outputData);
        }

        LatestValue<SharedResourcePtr> bufferQueue;
        SharedResourcePtr activeBuffer;
    };

    // A special graph node type for producing feedback from within the graph.
    //
    // Will pass its input through unaffected, while also buffering the same
    // signal into a circular buffer which should be drained by the GraphRenderer
    // via `promoteTapBuffers` and then served to the appropriate TapInNodes during
    // the render pass.
    template <typename FloatType>
    struct TapOutNode : public GraphNode<FloatType> {
        TapOutNode(NodeId id, FloatType const sr, int const blockSize)
            : GraphNode<FloatType>::GraphNode(id, sr, blockSize)
        {
            delayBuffer.resize(blockSize);
            std::fill_n(delayBuffer.data(), blockSize, FloatType(0));
        }

        int setProperty(std::string const& key, js::Value const& val, SharedResourceMap& resources) override
        {
            if (key == "name") {
                if (!val.isString())
                    return ReturnCode::InvalidPropertyType();

                auto ref = resources.getTapResource((js::String) val, [=]() {
                    return std::make_shared<AudioBufferResource>(1, GraphNode<FloatType>::getBlockSize());
                });

                tapBufferQueue.push(std::move(ref));
            }

            return GraphNode<FloatType>::setProperty(key, val);
        }

        void promoteTapBuffers(size_t numSamples) {
            // First order of business: grab the most recent feedback buffer to use if
            // there's anything in the queue. We do this here as opposed to in `process`
            // because we know that the GraphRenderer will call `promoteTapBuffers` before
            // running the graph traversal and calling `process`. Knowing that this step comes first,
            // we cycle in the appropriate active buffer here so that we have a chance to move the
            // read pointer before moving the write pointer below. This way the writer doesn't get
            // ahead of the reader, and the reader remains appropriately behind the writer.
            while (tapBufferQueue.size() > 0) {
                tapBufferQueue.pop(activeTapBuffer);
            }

            // If after the above we still don't have an active buffer, there's nothing to do
            if (activeTapBuffer == nullptr)
                return;

            // Here, we're good to go draining the buffered delay data into the tap line
            auto bufferView = activeTapBuffer->getChannelData(0);
            std::copy_n(delayBuffer.data(), numSamples, bufferView.data());
        }

        void process (BlockContext<FloatType> const& ctx) override {
            auto** inputData = ctx.inputData;
            auto* outputData = ctx.outputData[0];
            auto numChannels = ctx.numInputChannels;
            auto numSamples = ctx.numSamples;

            // We can shortcut if there's nothing to fill the feedback buffer with
            if (numChannels < 1 || numSamples > delayBuffer.size())
                return (void) std::fill_n(outputData, numSamples, FloatType(0));

            // Else, we write to our delay line and pass through our input
            auto* delayData = delayBuffer.data();

            elem::util::copy_cast_n(inputData[0], numSamples, delayData);
            std::copy_n(inputData[0], numSamples, outputData);
        }

        std::vector<float> delayBuffer;
        LatestValue<SharedResourcePtr> tapBufferQueue;
        SharedResourcePtr activeTapBuffer;
    };

    // The block of audio shared by the pipe nodes of a given name.
    template <typename FloatType>
    struct PipeBuffer {
        explicit PipeBuffer(size_t blockSize)
            : samples(blockSize)
        {}

        // Only touched on the realtime thread
        std::vector<FloatType> samples;

        // Lets a PipeInNode tell whether anything was written since it last ran
        std::atomic<uint32_t> numWrites { 0 };
    };

    // A special graph node type for reading a signal written elsewhere in the graph by
    // the PipeOutNode of the same name.
    //
    // This differs from TapInNode in that it reads the block that was written in the same
    // render pass, if the PipeOutNode ran first. Nodes run depth first in the order of their
    // parent's inlets, so that holds if a common parent lists the PipeOutNode before
    // whatever reads this node, and nothing reaches this node before that parent does.
    //
    // If this node runs first, as it must when the PipeOutNode's own input depends on it,
    // it reads the previous block instead. Emits silence if nothing was written since it
    // last ran, such as after the PipeOutNode was removed.
    template <typename FloatType>
    struct PipeInNode : public GraphNode<FloatType> {
        using GraphNode<FloatType>::GraphNode;

        int setProperty(std::string const& key, js::Value const& val, SharedResourceMap& resources) override
        {
            if (key == "name") {
                if (!val.isString())
                    return ReturnCode::InvalidPropertyType();

                auto ref = resources.getPipe<PipeBuffer<FloatType>>((js::String) val, [=]() {
                    return std::make_shared<PipeBuffer<FloatType>>(GraphNode<FloatType>::getBlockSize());
                });

                // Counting from here ignores anything left in the buffer by a PipeOutNode
                // that has already stopped
                auto const numWrites = ref->numWrites.load();
                sourceQueue.push({std::move(ref), numWrites});
            }

            return GraphNode<FloatType>::setProperty(key, val);
        }

        void process (BlockContext<FloatType> const& ctx) override {
            auto* outputData = ctx.outputData[0];
            auto numSamples = ctx.numSamples;

            while (sourceQueue.size() > 0) {
                sourceQueue.pop(source);
            }

            if (!source.buffer || numSamples > source.buffer->samples.size())
                return (void) std::fill_n(outputData, numSamples, FloatType(0));

            auto const numWrites = source.buffer->numWrites.load();

            if (numWrites == source.numWritesSeen)
                return (void) std::fill_n(outputData, numSamples, FloatType(0));

            source.numWritesSeen = numWrites;
            std::copy_n(source.buffer->samples.data(), numSamples, outputData);
        }

        struct Source {
            std::shared_ptr<PipeBuffer<FloatType>> buffer;
            uint32_t numWritesSeen = 0;
        };

        LatestValue<Source> sourceQueue;
        Source source;
    };

    // A special graph node type for sending a signal to the PipeInNodes of the same name,
    // without them depending on it as a child.
    //
    // Emits silence, so that it can be mixed in anywhere just to have it run.
    template <typename FloatType>
    struct PipeOutNode : public GraphNode<FloatType> {
        using GraphNode<FloatType>::GraphNode;

        int setProperty(std::string const& key, js::Value const& val, SharedResourceMap& resources) override
        {
            if (key == "name") {
                if (!val.isString())
                    return ReturnCode::InvalidPropertyType();

                bufferQueue.push(resources.getPipe<PipeBuffer<FloatType>>((js::String) val, [=]() {
                    return std::make_shared<PipeBuffer<FloatType>>(GraphNode<FloatType>::getBlockSize());
                }));
            }

            return GraphNode<FloatType>::setProperty(key, val);
        }

        void process (BlockContext<FloatType> const& ctx) override {
            auto** inputData = ctx.inputData;
            auto numSamples = ctx.numSamples;

            while (bufferQueue.size() > 0) {
                bufferQueue.pop(activeBuffer);
            }

            // Don't write if our root has become inactive, even if it's still fading out,
            // because the PipeOutNode that replaced this one may be writing to the same buffer
            if (ctx.active && ctx.numInputChannels > 0 && activeBuffer && numSamples <= activeBuffer->samples.size()) {
                std::copy_n(inputData[0], numSamples, activeBuffer->samples.data());
                activeBuffer->numWrites.fetch_add(1);
            }

            std::fill_n(ctx.outputData[0], numSamples, FloatType(0));
        }

        LatestValue<std::shared_ptr<PipeBuffer<FloatType>>> bufferQueue;
        std::shared_ptr<PipeBuffer<FloatType>> activeBuffer;
    };

} // namespace elem
