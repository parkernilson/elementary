#pragma once

#include "../GraphNode.h"
#include "../LatestValue.h"
#include "../Types.h"

#include "./helpers/Change.h"
#include "./helpers/StreamHelpers.h"


namespace elem
{

    template <typename FloatType>
    struct VariablePitchLerpReader;

    // SampleNode is a core builtin for sample playback.
    //
    // The sample file is loaded from disk or from virtual memory with a path set by the `path` property.
    // The sample is then triggered on the rising edge of an incoming pulse train, so
    // this node expects a single child node delivering that train.
    //
    // Files can also play from disk, if they were added as a StreamedFileResource. That sounds the
    // same, unless the disk can't keep up. Then this plays silence while its position moves on, and
    // raises a "streamLate" event.
    template <typename FloatType, typename ReaderType = VariablePitchLerpReader<float>>
    struct SampleNode : public GraphNode<FloatType> {
        using GraphNode<FloatType>::GraphNode;

        int setProperty(std::string const& key, js::Value const& val, SharedResourceMap& resources) override
        {
            if (key == "path") {
                if (!val.isString())
                    return ReturnCode::InvalidPropertyType();

                if (!resources.has((js::String) val))
                    return ReturnCode::InvalidPropertyValue();

                auto ref = resources.get((js::String) val);

                std::shared_ptr<FileStream> stream;

                if (ref->isStreamed()) {
                    stream = ref->openStream();

                    if (stream == nullptr)
                        return ReturnCode::InvalidPropertyValue();

                    stream->setStartOffset(startOffset.load());
                }

                newestStream = stream;
                sourceQueue.push({std::move(ref), std::move(stream)});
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
            auto* outputData = ctx.outputData[0];
            auto numChannels = ctx.numInputChannels;
            auto numSamples = ctx.numSamples;

            auto const sampleRate = GraphNode<FloatType>::getSampleRate();

            // First order of business: grab the most recent sample buffer to use if
            // there's anything in the queue. This behavior means that changing the buffer
            // while playing the sample will cause a discontinuity.
            while (sourceQueue.size() > 0) {
                sourceQueue.pop(activeSource);

                readers[0] = ReaderType(sampleRate, activeSource);
                readers[1] = ReaderType(sampleRate, activeSource);
            }

            // If we don't have an input trigger or an active buffer, we can just return here
            if (numChannels < 1 || activeSource.resource == nullptr)
                return (void) std::fill_n(outputData, numSamples, FloatType(0));

            // Now we expect the first input channel to carry a pulse train, and we
            // look through that input for the next rising edge. When that edge is found,
            // we process the current chunk and then allocate the next reader.
            auto const playbackMode = mode.load();
            auto const wantsLoop = mode == Mode::Loop;
            auto const ostart = startOffset.load();
            auto const ostop = stopOffset.load();

            // Optionally accept a second input signal specifying the playback rate
            auto const hasPlaybackRateSignal = numChannels >= 2;

            // Ask for what's needed next, based on where the readers are and the average rate
            auto const updateStream = [&]() {
                auto rateSum = hasPlaybackRateSignal ? 0.0 : (double) numSamples;

                for (size_t i = 0; hasPlaybackRateSignal && i < numSamples; ++i)
                    rateSum += (double) inputData[1][i];

                auto const averageRate = rateSum / (double) std::max<size_t>(1, numSamples);

                if (averageRate != 0)
                    forwards = averageRate > 0;

                std::array<Playhead, 2> playheads;
                size_t numPlayheads = 0;

                for (auto const& reader : readers) {
                    if (reader.isActive())
                        playheads[numPlayheads++] = reader.getPlayhead(ostart, ostop, averageRate, forwards, wantsLoop);
                }

                activeSource.stream->update(playheads.data(), numPlayheads);
            };

            if (activeSource.stream != nullptr)
                updateStream();

            bool wasTriggered = false;
            size_t numLate = 0;
            size_t numFailed = 0;

            for (size_t i = 0; i < numSamples; ++i) {
                auto cv = change(inputData[0][i]);
                auto const rate = hasPlaybackRateSignal ? inputData[1][i] : FloatType(1);

                // Rising edge
                if (cv > FloatType(0.5)) {
                    readers[currentReader & 1].noteOff();
                    readers[++currentReader & 1].noteOn(ostart);
                    wasTriggered = true;
                }

                // If we're in trigger mode then we can ignore falling edges
                if (cv < FloatType(-0.5) && playbackMode != Mode::Trigger) {
                    readers[currentReader & 1].noteOff();
                }

                // Process both readers for the current sample
                outputData[i] = readers[0].tick(ostart, ostop, rate, wantsLoop) + readers[1].tick(ostart, ostop, rate, wantsLoop);

                if (activeSource.stream != nullptr) {
                    numFailed += readers[0].failed || readers[1].failed;
                    numLate += readers[0].late || readers[1].late;
                }
            }

            if (activeSource.stream != nullptr) {
                // Don't wait for the next block to ask for what a new note needs
                if (wasTriggered)
                    updateStream();

                streamReport.add(numLate, numFailed);
            }
        }

        LatestValue<SampleSource> sourceQueue;
        SampleSource activeSource;

        // Only for setProperty
        std::weak_ptr<FileStream> newestStream;

        StreamReport streamReport;
        bool forwards = true;

        Change<FloatType> change;
        std::array<ReaderType, 2> readers;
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
    };

    // A helper struct for reading from sample data with variable rate using
    // linear interpolation.
    template <typename FloatType>
    struct VariablePitchLerpReader
    {
        VariablePitchLerpReader() = default;

        VariablePitchLerpReader(FloatType _sampleRate, SampleSource const& source)
            : sourceBuffer(source.resource)
            , stream(source.stream.get())
            , gapFade(_sampleRate)
            , sampleRate(_sampleRate)
            , gainSmoothAlpha(1.0 - std::exp(-1.0 / (0.01 * _sampleRate)))
        {}

        void noteOn(size_t const startOffset)
        {
            targetGain = FloatType(1);
            pos = (double) startOffset;
            gapFade.restart();
        }

        void noteOff()
        {
            targetGain = FloatType(0);
        }

        bool isActive() const
        {
            return pos >= 0.0 && (gain != FloatType(0) || targetGain != FloatType(0));
        }

        Playhead getPlayhead(size_t startOffset, size_t stopOffset, double rate, bool forwards, bool wantsLoop) const
        {
            Playhead head;
            head.position = pos;
            head.rate = rate;
            head.forwards = forwards;
            head.begin = startOffset;
            head.end = getEnd(stream->numFrames(), stopOffset);
            head.loops = wantsLoop;

            // After a note off, the gain takes 16 time constants of 10ms to reach 0
            if (targetGain == FloatType(0))
                head.framesNeeded = 0.17 * sampleRate * std::max(1.0, std::abs(rate));

            return head;
        }

        static size_t getEnd(size_t sourceLength, size_t stopOffset)
        {
            return sourceLength - std::min(sourceLength, stopOffset);
        }

        FloatType tick (size_t const startOffset, size_t const stopOffset, FloatType const stepSize, bool const wantsLoop)
        {
            late = false;
            failed = false;

            if (sourceBuffer == nullptr || !isActive())
                return FloatType(0);

            auto const bufferView = stream == nullptr ? sourceBuffer->getChannelData(0) : BufferView<float>(nullptr, 0);
            size_t const sourceLength = stream == nullptr ? bufferView.size() : stream->numFrames();
            size_t const end = getEnd(sourceLength, stopOffset);

            if (pos >= (double) end) {
                // There's nothing to loop if the start isn't before the end
                if (!wantsLoop || startOffset >= end) {
                    gapFade.reset();
                    return FloatType(0);
                }

                pos = (double) startOffset;
            }

            // Linear interpolation on the buffer read
            auto const readLeft = static_cast<size_t>(pos);
            auto const readRight = readLeft + 1 < sourceLength ? readLeft + 1 : 0;
            auto const frac = FloatType(pos - (double) readLeft);

            FloatType value = 0;

            if (stream == nullptr) {
                auto const left = bufferView.data()[readLeft];
                auto const right = bufferView.data()[readRight];
                value = left + frac * (right - left);
            } else {
                auto const* left = stream->find(readLeft);
                auto const* right = stream->find(readRight);
                auto const hasData = left != nullptr && right != nullptr;

                if (!hasData) {
                    failed = stream->failedToRead(left == nullptr ? readLeft : readRight);
                    late = !failed;
                }

                value = gapFade(hasData, hasData ? *left + frac * (*right - *left) : FloatType(0));
            }

            auto const out = gain * value;
            auto const gainSettled = std::abs(targetGain - gain) <= std::numeric_limits<FloatType>::epsilon();

            // Update our state
            pos = pos + (double) stepSize;
            gain = gainSettled ? targetGain : gain + gainSmoothAlpha * (targetGain - gain);
            gain = std::clamp(gain, FloatType(0), FloatType(1));

            // And return
            return out;
        }

        SharedResourcePtr sourceBuffer;

        // If this is set, it's used in place of the buffer's data. The node keeps it alive.
        FileStream* stream = nullptr;
        GapFade<FloatType> gapFade;

        // Whether the last tick was missing data, because it was late or couldn't be read
        bool late = false;
        bool failed = false;

        FloatType sampleRate = 0;
        FloatType gainSmoothAlpha = 0;
        FloatType targetGain = 0;
        FloatType gain = 0;
        double pos = 0;
    };

} // namespace elem
