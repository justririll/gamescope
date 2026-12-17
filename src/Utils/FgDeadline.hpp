#pragma once

#include <cstdint>
#include <optional>

namespace gamescope::fg
{
using Stamp = uint64_t;

// All times are CLOCK_MONOTONIC ns. Slots are strictly increasing host
// presentation sequence IDs, not callback counts or rounded display FPS.
struct Original
{
    Stamp sequence;
    Stamp readyNs;
    Stamp dueSlot;
};

struct Generated
{
    Stamp from;
    Stamp to;
    Stamp readyNs;
    Stamp targetSlot;
};

enum class Decision { None, Original, Generated };

class Deadline
{
public:
    // Pass the latest *ready and due* original, not a future original.
    // The generation candidate must be produced against the latest known
    // pair; pass its right endpoint as newestOriginalSequence even when the
    // original is not due yet. Any new source epoch resets this object.
    Decision decide(Stamp slot, Stamp nowNs, Stamp deadlineNs,
                    std::optional<Original> original,
                    std::optional<Generated> generated,
                    Stamp newestOriginalSequence)
    {
        if (m_seenSlot && slot < *m_seenSlot)
            return Decision::None;
        m_seenSlot = slot;
        if (m_presentedSlot && *m_presentedSlot == slot)
            return Decision::None;

        if (original && original->dueSlot <= slot && original->readyNs <= nowNs &&
            (!m_lastOriginal || original->sequence > *m_lastOriginal))
        {
            m_lastOriginal = original->sequence;
            m_presentedSlot = slot;
            return Decision::Original;
        }

        if (!generated || !m_lastOriginal || generated->targetSlot != slot ||
            nowNs > deadlineNs || generated->readyNs > nowNs ||
            generated->from != *m_lastOriginal || generated->to != newestOriginalSequence ||
            generated->to <= generated->from || generated->to - generated->from != 1 ||
            (m_insertedTo && *m_insertedTo == generated->to))
            return Decision::None;

        m_insertedTo = generated->to;
        m_presentedSlot = slot;
        return Decision::Generated;
    }

private:
    std::optional<Stamp> m_seenSlot;
    std::optional<Stamp> m_presentedSlot;
    std::optional<Stamp> m_lastOriginal;
    std::optional<Stamp> m_insertedTo;
};
} // namespace gamescope::fg
