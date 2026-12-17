#ifndef PAIRSTATE_MATH_H
#define PAIRSTATE_MATH_H

/*
 * Picture pure operation on state + "superposition state".
 *
 * Why extract it separately:
 * "Filter out all pairs similar to this picture" will delete the other side of the invalid pair, so it appears
 * "invalid d + removed e" is a state that cannot be expressed by one-dimensional enumeration. Used here
 * state (main state) + removedMask (which side of this pair was deleted) two fields represent,
 * All flip/merge rules are concentrated in this file, which can be called directly by the window or run a single test separately.
 * (See Group 16 of build/import_test/foldercompare_test.cpp).
 *
 * Agreement:
 * · removedMask may be non-0 only when state is Invalid*;
 * · The valid pair (RemovedA/B/Both) status itself is enough, and the superposition bit is no longer retained;
 * · At the moment Invalid* -> Pending, the overlay bit must be translated into a true state, otherwise it will appear
 * "The status says Pending, but the files on that side are still in duplicate."
 */

#include <QtGlobal>

enum PairState {
    Pending,      // Waiting for processing
    RemovedA,     // A was removed
    RemovedB,
    RemovedBoth,
    Skipped,      // jump
    InvalidA,     // A was removed from another pair
    InvalidB,
    InvalidBoth
};

/* Whether it is Invalid state */
inline bool isInvalidPairState(PairState s) {
    return s == PairState::InvalidA || s == PairState::InvalidB
        || s == PairState::InvalidBoth;
}

/* Bits of removedMask: which side has been removed by "this pair" */
enum : quint8 {
    SideBitA = 1,
    SideBitB = 2
};

/*
 * The state of this pair after removing one side.
 * · Valid pair (Pending/Skipped/Removed*) -> converges to RemovedA/B/Both, the superposition bit is cleared;
 * · Failed pair -> Status retention Invalid* (click it to jump back to the pair that caused the problem), only the superposition bit is recorded.
 */
inline void applyRemovalToState(PairState &state, quint8 &mask, bool sideA)
{
    const quint8 bit = sideA ? SideBitA : SideBitB;

    if (isInvalidPairState(state)) {
        mask = quint8(mask | bit);
        return;
    }

    quint8 m = quint8(mask | bit);
    if (state == PairState::RemovedA)       m = quint8(m | SideBitA);
    else if (state == PairState::RemovedB)  m = quint8(m | SideBitB);
    else if (state == PairState::RemovedBoth) m = quint8(m | SideBitA | SideBitB);

    mask = 0;
    state = ((m & (SideBitA | SideBitB)) == (SideBitA | SideBitB))
                ? PairState::RemovedBoth
                : ((m & SideBitA) ? PairState::RemovedA : PairState::RemovedB);
}

/*
 * The state after swapping left and right.
 * RemovedA/InvalidA These are **relative to the current A/B**. Only the subscripts are changed and the status is not changed.
 * "Removed" will go to the other side.
 */
inline quint8 flipMaskSides(quint8 mask)
{
    const quint8 wasA = (mask & SideBitA) ? SideBitB : 0;
    const quint8 wasB = (mask & SideBitB) ? SideBitA : 0;
    return quint8(wasA | wasB);
}

inline void flipStateSides(PairState &state, quint8 &mask)
{
    switch (state) {
    case PairState::RemovedA: state = PairState::RemovedB; break;
    case PairState::RemovedB: state = PairState::RemovedA; break;
    case PairState::InvalidA: state = PairState::InvalidB; break;
    case PairState::InvalidB: state = PairState::InvalidA; break;
    default: break;   // Pending / Skipped / RemovedBoth / InvalidBoth Symmetrical
    }

    mask = flipMaskSides(mask);
}

/* When Invalid* -> Pending, translate "the side that has been deleted in the superposition state" into the true state */
inline void promoteInvalidState(PairState &state, quint8 &mask)
{
    if (mask == 0) {
        state = PairState::Pending;
        return;
    }
    const quint8 m = mask;
    mask = 0;
    state = ((m & (SideBitA | SideBitB)) == (SideBitA | SideBitB))
                ? PairState::RemovedBoth
                : ((m & SideBitA) ? PairState::RemovedA : PairState::RemovedB);
}

/*
 * ===== The second superposition axis: failure bit (invalidMask) =====
 *
 * Why state is not enough:
 * InvalidA/InvalidB/InvalidBoth is just a variant of Pending. If a pair has been
 * It is judged as Skipped (jump) or Removed*, which can no longer be expressed in PairState
 * "One side of me was removed by [the other pair]".
 *
 * Typical bug:
 * There are two pairs A-B and B-C; first remove A-B from Jump, and then remove B from B-C.
 * At this point A-B is still Skipped - but the B it references has been moved into duplicate/.
 * Then change A-B back to Pending, restorePairToPending will move B back from duplicate,
 * And the B-C that "really deleted B" still says RemovedB:. The disk and list will no longer match.
 *
 * So the failure must be recorded independently:
 * · invalidMask records "which side was removed by the other pair" (bit mask, isomorphic to removedMask);
 * · Its processing of Pending remains unchanged (still downgraded to Invalid*), so the old display/jump logic remains the same;
 * · For Skipped / Removed*, only state is set and state is not changed, and it is displayed as "Skipped + InvalidB".
 * Any judgment of "whether to move the file or not" must ask pairLooksInvalid(), not just state.
 */
inline quint8 invalidBitsOfState(PairState s)
{
    switch (s) {
    case PairState::InvalidA:   return SideBitA;
    case PairState::InvalidB:   return SideBitB;
    case PairState::InvalidBoth: return quint8(SideBitA | SideBitB);
    default: return 0;
    }
}

/* Whether "one side of this pair is no longer there" (whether this pair was deleted or another pair was deleted) */
inline bool pairLooksInvalid(PairState s, quint8 invalidMask)
{
    return isInvalidPairState(s) || invalidMask != 0;
}

/*
 * Which side of this pair [self] has been deleted (bit mask).
 *
 * The information of the valid pair is in state (RemovedA/B/Both), and the information of the invalid pair is in removedMask.
 * (The status must remain at Invalid* to jump back to the pair that caused the incident). This function combines two places into one,
 * Used for "recovery": recovery can only undo what [this pair] has done, and cannot make decisions for other pairs.
 */
inline quint8 ownRemovalBits(PairState s, quint8 removedMask)
{
    quint8 m = removedMask;
    switch (s) {
    case PairState::RemovedA:    m = quint8(m | SideBitA); break;
    case PairState::RemovedB:    m = quint8(m | SideBitB); break;
    case PairState::RemovedBoth: m = quint8(m | SideBitA | SideBitB); break;
    default: break;   // Pending / Skipped / Invalid* See only removedMask
    }
    return m;
}

/* Reverse "Which Invalid state should be displayed" from invalidMask */
inline PairState invalidStateFromMask(quint8 mask)
{
    if (!(mask & SideBitA) && !(mask & SideBitB)) return PairState::Pending;
    if ((mask & SideBitA) && (mask & SideBitB))   return PairState::InvalidBoth;
    return (mask & SideBitA) ? PairState::InvalidA : PairState::InvalidB;
}


#endif // PAIRSTATE_MATH_H
