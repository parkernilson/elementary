#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <utility>


namespace elem
{

    //==============================================================================
    // A lock-free, single producer, single consumer handoff that holds only the most
    // recently pushed value.
    //
    // Use this in place of SingleWriterSingleReaderQueue when the reader only wants the
    // newest value. A queue fills up when the reader stops, as it does when an audio engine
    // is paused, and can then drop the newest value. Here a push always succeeds, replacing
    // any value that the reader hasn't taken.
    //
    // This is a triple buffer: the writer owns one slot, the reader owns another, and they
    // each trade theirs for the shared middle slot.
    template <typename T>
    class LatestValue
    {
    public:
        void push (T&& value)
        {
            slots[back] = std::move(value);
            back = middle.exchange(back | freshBit, std::memory_order_acq_rel) & indexMask;

            // Release a replaced value here on the writer's thread, rather than keeping
            // it alive until the next push.
            slots[back] = T {};
        }

        bool pop (T& value)
        {
            if (size() == 0)
                return false;

            front = middle.exchange(front, std::memory_order_acq_rel) & indexMask;
            value = std::move(slots[front]);
            return true;
        }

        // Either 0 or 1
        size_t size() const
        {
            return (middle.load(std::memory_order_acquire) & freshBit) != 0 ? 1 : 0;
        }

    private:
        static constexpr unsigned freshBit = 4;
        static constexpr unsigned indexMask = 3;

        std::array<T, 3> slots {};
        std::atomic<unsigned> middle { 1 };

        unsigned back = 0;
        unsigned front = 2;
    };

} // namespace elem
