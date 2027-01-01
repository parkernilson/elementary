#pragma once

#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <string>

#include "../../FileStream.h"
#include "../../GraphNode.h"
#include "../../SharedResource.h"


namespace elem
{

    // A resource to play, and a stream of it if it's played from disk
    struct SampleSource {
        SharedResourcePtr resource;
        std::shared_ptr<FileStream> stream;
    };

    // Reads an offset in frames. Returns false if it's negative.
    inline bool parseFrameOffset(js::Number value, size_t& result)
    {
        // Above this, a double can't hold every whole number
        constexpr double maxOffset = 9007199254740992.0;

        if (!(value > -1.0))
            return false;

        result = static_cast<size_t>(std::clamp(value, 0.0, maxOffset));
        return true;
    }

    // Hides the clicks at both ends of a gap in the data, and changes nothing when there's no gap.
    //
    // A gap isn't known ahead of time, so there's nothing left to fade out when it starts.
    // Instead, this holds the last value and fades that.
    template <typename FloatType>
    struct GapFade
    {
        GapFade() = default;
        explicit GapFade(double sampleRate) : step(FloatType(1.0 / (0.005 * sampleRate))) {}

        // Call this when playing from a new position
        void restart()
        {
            gain = FloatType(1);
            heldGain = FloatType(0);
        }

        void reset()
        {
            restart();
            last = FloatType(0);
        }

        FloatType operator() (bool hasData, FloatType x)
        {
            if (hasData && gain == FloatType(1) && heldGain == FloatType(0))
                return last = x;

            if (!hasData && gain > FloatType(0)) {
                held = last;
                heldGain = FloatType(1);
                gain = FloatType(0);
            }

            last = held * heldGain;
            heldGain = std::max(FloatType(0), heldGain - step);

            if (hasData) {
                last += x * gain;
                gain = std::min(FloatType(1), gain + step);
            }

            return last;
        }

        FloatType step = FloatType(1);
        FloatType gain = FloatType(1);
        FloatType last = FloatType(0);
        FloatType held = FloatType(0);
        FloatType heldGain = FloatType(0);
    };

    // Counts the output frames that were missing data, and raises events for them
    //
    // - "streamLate" when the data wasn't read in time
    // - "streamError" when it couldn't be read
    struct StreamReport
    {
        // For the audio thread, once per block
        void add(size_t numLate, size_t numFailed)
        {
            if (numLate > 0) late.fetch_add(numLate, std::memory_order_relaxed);
            if (numFailed > 0) failed.fetch_add(numFailed, std::memory_order_relaxed);
        }

        template <typename FloatType>
        void raiseEvents(GraphNode<FloatType>& node, std::function<void(std::string const&, js::Value)>& eventHandler)
        {
            auto const raise = [&](std::string const& type, size_t frames) {
                if (frames > 0) {
                    eventHandler(type, js::Object({
                        {"source", node.getPropertyWithDefault("name", js::Value())},
                        {"path", node.getPropertyWithDefault("path", js::Value())},
                        {"frames", js::Number(frames)},
                    }));
                }
            };

            raise("streamLate", late.exchange(0, std::memory_order_relaxed));
            raise("streamError", failed.exchange(0, std::memory_order_relaxed));
        }

    private:
        std::atomic<size_t> late { 0 };
        std::atomic<size_t> failed { 0 };
    };

} // namespace elem
