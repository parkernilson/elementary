#pragma once

#include "../../GraphNode.h"
#include "../../LatestValue.h"
#include "../../Types.h"

#include "../helpers/Change.h"
#include "../helpers/GainFade.h"
#include "../helpers/FloatUtils.h"
#include "../helpers/StreamHelpers.h"


namespace elem
{

    template <typename FloatType>
    struct MCVariablePitchReader;

    // SampleNode is a core builtin for sample playback.
    //
    // The sample file is loaded from disk or from virtual memory with a path set by the `path` property.
    // The sample is then triggered on the rising edge of an incoming pulse train, so
    // this node expects a single child node delivering that train.
    //
    // Files can also play from disk, in the same way as with SampleNode.
    template <typename FloatType>
    struct MCSampleNode : public GraphNode<FloatType> {
        using GraphNode<FloatType>::GraphNode;

        int setProperty(std::string const& key, js::Value const& val, SharedResourceMap& resources) override
        {
            if (key == "path") {
                if (!val.isString())
                    return ReturnCode::InvalidPropertyType();

                if (!resources.has((js::String) val))
                    return ReturnCode::InvalidPropertyValue();

                auto ref = resources.get((js::String) val);

                Source source;

                if (ref->isStreamed()) {
                    source.stream = ref->openStream();

                    if (source.stream == nullptr)
                        return ReturnCode::InvalidPropertyValue();

                    source.stream->setStartOffset(startOffset.load());

                    // One for each channel of the file, for both readers
                    auto fades = std::make_shared<std::vector<GapFade<FloatType>>>(
                        readers.size() * source.stream->numChannels(), GapFade<FloatType>(GraphNode<FloatType>::getSampleRate()));

                    source.gapFades = fades->data();
                    source.stream->nodeData = std::move(fades);
                }

                newestStream = source.stream;
                source.resource = std::move(ref);
                sourceQueue.push(std::move(source));
            }

            if (key == "mode") {
                if (!val.isString())
                    return ReturnCode::InvalidPropertyType();

                auto v = (js::String) val;

                if (v == "trigger") { mode.store(Mode::Trigger); }
                if (v == "gate") { mode.store(Mode::Gate); }
                if (v == "loop") { mode.store(Mode::Loop); }
            }

            if (key == "startOffset") {
                if (!val.isNumber())
                    return ReturnCode::InvalidPropertyType();

                size_t offset = 0;

                if (!parseFrameOffset((js::Number) val, offset))
                    return ReturnCode::InvalidPropertyValue();

                startOffset.store(offset);

                if (auto stream = newestStream.lock())
                    stream->setStartOffset(offset);
            }

            if (key == "stopOffset") {
                if (!val.isNumber())
                    return ReturnCode::InvalidPropertyType();

                size_t offset = 0;

                if (!parseFrameOffset((js::Number) val, offset))
                    return ReturnCode::InvalidPropertyValue();

                stopOffset.store(offset);
            }

            if (key == "playbackRate") {
                if (!val.isNumber())
                    return ReturnCode::InvalidPropertyType();

                playbackRate.store((js::Number) val);
            }

            return GraphNode<FloatType>::setProperty(key, val);
        }

        void reset() override {
            readers[0].noteOff();
            readers[1].noteOff();
        }

        void processEvents(std::function<void(std::string const&, js::Value)>& eventHandler) override {
            streamReport.raiseEvents(*this, eventHandler);
        }

        void process (BlockContext<FloatType> const& ctx) override {
            auto** inputData = ctx.inputData;
            auto** outputData = ctx.outputData;
            auto numIns = ctx.numInputChannels;
            auto numOuts = ctx.numOutputChannels;
            auto numSamples = ctx.numSamples;

            auto const sampleRate = GraphNode<FloatType>::getSampleRate();

            // First order of business: grab the most recent sample buffer to use if
            // there's anything in the queue. This behavior means that changing the buffer
            // while playing the sample will cause a discontinuity.
            while (sourceQueue.size() > 0) {
                sourceQueue.pop(activeSource);

                for (size_t i = 0; i < readers.size(); ++i) {
                    auto* stream = activeSource.stream.get();
                    auto* gapFades = stream != nullptr ? activeSource.gapFades + i * stream->numChannels() : nullptr;
                    readers[i] = MCVariablePitchReader<FloatType>(sampleRate, activeSource.resource, stream, gapFades);
                }
            }

            // First we clear the output buffers
            for (size_t j = 0; j < numOuts; ++j) {
                std::fill_n(outputData[j], numSamples, FloatType(0));
            }

            // Then if we don't have an input trigger or an active buffer,
            // we can then just return here
            if (numIns < 1 || activeSource.resource == nullptr) {
                return;
            }

            // Now we expect the first input channel to carry a pulse train, and we
            // look through that input for the next rising edge. When that edge is found,
            // we process the current chunk and then allocate the next reader.
            auto const playbackMode = mode.load();
            auto const wantsLoop = mode == Mode::Loop;
            auto const ostart = startOffset.load();
            auto const ostop = stopOffset.load();
            auto const rate = playbackRate.load();

            size_t i = 0;
            size_t j = 0;

            if (rate != 0)
                forwards = rate > 0;

            // Ask for what's needed next, based on where the readers are
            auto const updateStream = [&]() {
                std::array<Playhead, 2> playheads;
                size_t numPlayheads = 0;

                for (auto& reader : readers) {
                    if (reader.isActive())
                        playheads[numPlayheads++] = reader.getPlayhead(rate, forwards, numSamples);
                }

                activeSource.stream->update(playheads.data(), numPlayheads);
            };

            if (activeSource.stream != nullptr)
                updateStream();

            bool wasTriggered = false;
            size_t numLate = 0;
            size_t numFailed = 0;

            // Adds the output of both readers for [i, j]
            auto const readUntilNow = [&]() {
                for (auto& reader : readers)
                    reader.sumInto(outputData, numOuts, i, j - i, rate);

                numLate += std::max(readers[0].numLate, readers[1].numLate);
                numFailed += std::max(readers[0].numFailed, readers[1].numFailed);
            };

            for (j = 0; j < numSamples; ++j) {
                auto cv = change(inputData[0][j]);

                if (cv > FloatType(0.5)) {
                    readUntilNow();

                    // Update voice state
                    readers[currentReader & 1].noteOff();
                    readers[++currentReader & 1].noteOn(ostart, ostop, wantsLoop);
                    wasTriggered = true;

                    // Update counters
                    i = j;
                }

                // If we're in trigger mode then we can ignore falling edges
                if (cv < FloatType(-0.5) && playbackMode != Mode::Trigger) {
                    readUntilNow();

                    // Update voice state
                    readers[currentReader & 1].noteOff();

                    // Break so we can update our sample counters
                    // Update counters
                    i = j;
                }
            }

            readUntilNow();

            if (activeSource.stream != nullptr) {
                // Don't wait for the next block to ask for what a new note needs
                if (wasTriggered)
                    updateStream();

                streamReport.add(numLate, numFailed);
            }
        }

        struct Source : SampleSource {
            // Owned by the stream
            GapFade<FloatType>* gapFades = nullptr;
        };

        LatestValue<Source> sourceQueue;
        Source activeSource;

        // Only for setProperty
        std::weak_ptr<FileStream> newestStream;

        StreamReport streamReport;
        bool forwards = true;

        Change<FloatType> change;
        std::array<MCVariablePitchReader<FloatType>, 2> readers;
        size_t currentReader = 0;

        enum class Mode
        {
            Trigger = 0,
            Gate = 1,
            Loop = 2,
        };

        std::atomic<Mode> mode = Mode::Trigger;
        std::atomic<size_t> startOffset = 0;
        std::atomic<size_t> stopOffset = 0;
        std::atomic<double> playbackRate = 1.0;
    };

    // A helper struct for reading from sample data with variable rate using
    // linear interpolation.
    template <typename FloatType>
    struct MCVariablePitchReader
    {
        MCVariablePitchReader()
            : sourceBuffer(nullptr), gainFade(44100.0, 4.0, 4.0)
        {}

        // The stream is for a file that's played from disk, and can be null. It needs a GapFade
        // for each channel of the file. The node keeps both alive.
        MCVariablePitchReader(FloatType _sampleRate, SharedResourcePtr _sourceBuffer, FileStream* _stream, GapFade<FloatType>* _gapFades)
            : sourceBuffer(_sourceBuffer), stream(_stream), gapFades(_gapFades), sampleRate(_sampleRate), gainFade(_sampleRate, 4.0, 4.0)
        {}

        void noteOn(size_t _startOffset, size_t _stopOffset, bool wantsLoop)
        {
            gainFade.fadeIn();

            startOffset = (double) _startOffset;
            stopOffset = (double) _stopOffset;
            shouldLoop = wantsLoop;
            pos = startOffset;

            for (size_t i = 0; stream != nullptr && i < stream->numChannels(); ++i)
                gapFades[i].restart();
        }

        void noteOff()
        {
            gainFade.fadeOut();
        }

        bool isActive()
        {
            return pos >= 0.0 && (gainFade.on() || !gainFade.settled());
        }

        Playhead getPlayhead(double rate, bool forwards, size_t blockSize)
        {
            auto const length = stream->numFrames();

            Playhead head;
            head.position = pos;
            head.rate = rate;
            head.forwards = forwards;
            head.begin = static_cast<size_t>(startOffset);
            head.end = length - std::min(length, static_cast<size_t>(stopOffset));
            head.loops = shouldLoop;

            // After a note off, this only has to last for the 4ms fade
            if (!gainFade.on())
                head.framesNeeded = (0.005 * sampleRate + (double) blockSize) * std::max(1.0, std::abs(rate));

            return head;
        }

        FloatType lerpRead(BufferView<float> const& view, double pos)
        {
            auto* data = view.data();
            auto size = view.size();

            if (pos < 0.0)
                return FloatType(0);

            auto left = static_cast<size_t>(pos);
            auto right = left + 1;
            auto alpha = pos - (double) left;

            if (left >= size)
                return FloatType(0);

            if (right >= size)
                return data[left];

            return lerp(static_cast<float>(alpha), data[left], data[right]);
        }

        // Does the same as `lerpRead`, for a file that's played from disk
        FloatType streamRead(size_t channel, double pos)
        {
            auto& gapFade = gapFades[channel];
            auto const size = stream->numFrames();

            if (pos < 0.0 || pos >= (double) size) {
                gapFade.reset();
                return FloatType(0);
            }

            auto const left = static_cast<size_t>(pos);
            auto const right = std::min(left + 1, size - 1);
            auto const alpha = pos - (double) left;

            auto const* leftData = stream->find(left);
            auto const leftOffset = channel * stream->channelStride();
            auto const* rightData = stream->find(right);
            auto const rightOffset = channel * stream->channelStride();

            if (leftData == nullptr || rightData == nullptr) {
                // All channels are missing together, so count them once
                if (channel == 0)
                    ++(stream->failedToRead(leftData == nullptr ? left : right) ? numFailed : numLate);

                return gapFade(false, FloatType(0));
            }

            return gapFade(true, lerp(static_cast<float>(alpha), leftData[leftOffset], rightData[rightOffset]));
        }

        void sumInto(FloatType** outputData, size_t numOuts, size_t writeOffset, size_t numSamples, double playbackRate)
        {
            numLate = 0;
            numFailed = 0;

            // A voice that's silent doesn't need its data, so it can't be late either
            if (stream != nullptr && !isActive())
                return;

            elem::GainFade<FloatType> localFade(gainFade);

            double readStart = startOffset;
            double readStop = 0;

            for (size_t i = 0; i < std::min(numOuts, sourceBuffer->numChannels()); ++i) {
                auto bufferView = sourceBuffer->getChannelData(i);
                size_t const sourceLength = stream == nullptr ? bufferView.size() : stream->numFrames();

                readStop = static_cast<double>(sourceLength) - stopOffset;

                // There's nothing to loop if the start isn't before the end
                if (shouldLoop && readStart >= readStop)
                    return;

                // Reinitialize the local copy to match our member instance
                localFade = gainFade;

                for (size_t j = 0; j < numSamples; ++j) {
                    double readPos = pos + static_cast<double>(j) * playbackRate;

                    if (readPos >= readStop) {
                        if (shouldLoop) {
                            readPos = readStart + std::fmod(readPos - readStart, readStop - readStart);
                        } else {
                            if (stream != nullptr)
                                gapFades[i].reset();

                            continue;
                        }
                    }

                    outputData[i][writeOffset + j] += localFade(stream == nullptr ? lerpRead(bufferView, readPos) : streamRead(i, readPos));
                }
            }

            // Here we have a localFade instance that has finished running over a block, which
            // represents where our class instance should now be
            gainFade = localFade;

            // And update our position
            pos += static_cast<double>(numSamples) * playbackRate;

            if (pos >= readStop && shouldLoop) {
                pos = readStart + std::fmod(pos - readStart, readStop - readStart);
            }
        }

        SharedResourcePtr sourceBuffer;

        // If this is set, it's used in place of the buffer's data
        FileStream* stream = nullptr;
        GapFade<FloatType>* gapFades = nullptr;

        // Output frames that were missing data in the last call to `sumInto`
        size_t numLate = 0;
        size_t numFailed = 0;

        double sampleRate = 0;
        GainFade<FloatType> gainFade;
        bool shouldLoop = false;
        double stopOffset = 0;
        double startOffset = 0;
        double pos = 0;
    };

} // namespace elem
