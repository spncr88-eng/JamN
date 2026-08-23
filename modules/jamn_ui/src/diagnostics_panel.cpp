#include "jamn_ui/diagnostics_panel.h"

#include <cstdio>

#include "jamn_ui/session_panel.h"

namespace jamn::ui {
namespace {

constexpr int kStatusRowHeight = 22;
constexpr float kBodyFontHeight = 13.0f;

bool SameRow(const DiagnosticsRow& lhs, const DiagnosticsRow& rhs) {
    return lhs.present == rhs.present && lhs.peerId == rhs.peerId && lhs.p99TransitUs == rhs.p99TransitUs &&
           lhs.playoutTargetUs == rhs.playoutTargetUs && lhs.publishedOffsetUs == rhs.publishedOffsetUs &&
           lhs.offsetLocked == rhs.offsetLocked && lhs.inboundDepth == rhs.inboundDepth &&
           lhs.inboundDropped == rhs.inboundDropped && lhs.lateDrops == rhs.lateDrops;
}

// Field by field rather than memcmp, the same trap SessionPanel's comparison
// documents: the padding in a struct of mixed-width integers is
// indeterminate, so a byte compare can report a change that is not one.
bool SameSnapshot(const DiagnosticsSnapshot& lhs, const DiagnosticsSnapshot& rhs) {
    if (lhs.audioDeviceOpen != rhs.audioDeviceOpen || lhs.haveData != rhs.haveData ||
        lhs.scheduledCount != rhs.scheduledCount || lhs.heldCount != rhs.heldCount ||
        lhs.notesRejectedByScheduler != rhs.notesRejectedByScheduler ||
        lhs.peersExhausted != rhs.peersExhausted) {
        return false;
    }
    for (std::size_t index = 0; index < DiagnosticsSnapshot::kMaxRows; ++index) {
        if (!SameRow(lhs.rows[index], rhs.rows[index])) return false;
    }
    return true;
}

int PresentCount(const DiagnosticsSnapshot& snapshot) {
    int count = 0;
    for (std::size_t index = 0; index < DiagnosticsSnapshot::kMaxRows; ++index) {
        if (snapshot.rows[index].present) ++count;
    }
    return count;
}

}  // namespace

std::string FormatMicros(std::int64_t us) {
    if (us > -1000 && us < 1000) return std::to_string(us) + " us";

    // One decimal of a millisecond. snprintf rather than a stream, to keep
    // this a plain function over plain integers - it is called from paint().
    char buffer[32];
    const double ms = static_cast<double>(us) / 1000.0;
    std::snprintf(buffer, sizeof(buffer), "%.1f ms", ms);
    return buffer;
}

std::string FormatOffset(std::int64_t us, bool locked) {
    // Never a bare number when the clock has not locked. Zero is a perfectly
    // legitimate estimate as well as the never-measured value, so printing it
    // either way would present "we have no idea" as "perfectly in sync" - the
    // one reading that would send somebody looking for a bug elsewhere.
    if (!locked) return "offset not locked";
    return std::string("offset ") + (us >= 0 ? "+" : "") + FormatMicros(us);
}

std::string DiagnosticsRowText(const DiagnosticsRow& row) {
    std::string text = "Peer " + std::to_string(row.peerId);
    text += "   p99 " + FormatMicros(row.p99TransitUs);
    text += "   target " + FormatMicros(row.playoutTargetUs);

    // **Marked, not hidden.** The target now decays toward the floor once
    // per block even while a peer is silent, but its p99 ages out of the
    // 5-second window well before that decay finishes, so a stopped peer
    // still shows a nonzero target beside a zero p99 for a while. Both
    // numbers are right and the pair looks wrong; saying which one is stale
    // is cheaper than fielding the bug report. Still fires once the target
    // has fully decayed to the floor, since that is also `p99 == 0` with a
    // nonzero target.
    if (row.p99TransitUs == 0 && row.playoutTargetUs > 0) text += " (held)";

    text += "   " + FormatOffset(row.publishedOffsetUs, row.offsetLocked);
    text += "   ring " + std::to_string(row.inboundDepth);
    if (row.inboundDropped > 0) text += " (-" + std::to_string(row.inboundDropped) + ")";
    text += "   late " + std::to_string(row.lateDrops);
    return text;
}

std::string DiagnosticsStatusText(const DiagnosticsSnapshot& snapshot) {
    // Ordered by how completely each case invalidates everything below it.
    if (!snapshot.audioDeviceOpen) {
        return "No audio device, so nothing is measured. These numbers come from the audio callback.";
    }
    if (!snapshot.haveData) return "Waiting for the first audio block.";

    const int peers = PresentCount(snapshot);
    std::string text = peers == 0 ? std::string("No peers. Nothing is crossing the network.")
                                  : std::to_string(peers) + (peers == 1 ? " peer." : " peers.");
    text += "   queued " + std::to_string(snapshot.scheduledCount);
    text += "   held " + std::to_string(snapshot.heldCount);
    text += "   rejected " + std::to_string(snapshot.notesRejectedByScheduler);
    // Only when it has moved. It never should - it takes more peers holding
    // slots at once than there are slots - so a reader seeing it at all
    // should be seeing it because something is wrong, not because it is
    // always on screen reading zero.
    if (snapshot.peersExhausted > 0) {
        text += "   SLOTS EXHAUSTED " + std::to_string(snapshot.peersExhausted);
    }
    return text;
}

void DiagnosticsPanel::SetSnapshotSource(std::function<DiagnosticsSnapshot()> source) {
    snapshotSource_ = std::move(source);
}

void DiagnosticsPanel::Poll() {
    if (!snapshotSource_) return;

    // Pulled even while hidden, and the source drains on this call - see the
    // header. Only the repaint is skipped when there is nothing on screen to
    // repaint.
    const DiagnosticsSnapshot fresh = snapshotSource_();
    if (SameSnapshot(fresh, snapshot_)) return;

    snapshot_ = fresh;
    if (isVisible()) repaint();
}

void DiagnosticsPanel::resized() {
    auto bounds = getLocalBounds();
    statusBounds_ = bounds.removeFromTop(kStatusRowHeight);
    rowsBounds_ = bounds;
}

void DiagnosticsPanel::paint(juce::Graphics& graphics) {
    graphics.setFont(juce::Font(juce::FontOptions(kBodyFontHeight)));

    const bool measuring = snapshot_.audioDeviceOpen && snapshot_.haveData;
    graphics.setColour(measuring ? juce::Colours::white : juce::Colours::orange);
    graphics.drawText(DiagnosticsStatusText(snapshot_), statusBounds_, juce::Justification::centredLeft,
                      true);

    if (!measuring) return;

    // Compacted, so a peer leaving slot 2 does not leave a hole above the one
    // in slot 3 - the array is a fixed-capacity table, not a display order.
    std::array<const DiagnosticsRow*, DiagnosticsSnapshot::kMaxRows> present{};
    int presentCount = 0;
    for (std::size_t index = 0; index < DiagnosticsSnapshot::kMaxRows; ++index) {
        if (snapshot_.rows[index].present) {
            present[static_cast<std::size_t>(presentCount)] = &snapshot_.rows[index];
            ++presentCount;
        }
    }
    if (presentCount == 0) return;

    for (int index = 0; index < presentCount; ++index) {
        // RosterRowBounds, not a second copy of it: tiling N rows into a
        // height so the last one reaches the bottom is the same decision
        // SessionPanel already made, and its header explains why a single
        // `height / rowCount` is not good enough.
        const RowBounds row = RosterRowBounds(rowsBounds_.getWidth(), rowsBounds_.getHeight(), index,
                                              presentCount);
        const juce::Rectangle<int> area(rowsBounds_.getX() + row.x, rowsBounds_.getY() + row.y, row.width,
                                        row.height);

        if (index % 2 == 1) {
            graphics.setColour(juce::Colours::white.withAlpha(0.06f));
            graphics.fillRect(area);
        }

        graphics.setColour(juce::Colours::white);
        graphics.drawText(DiagnosticsRowText(*present[static_cast<std::size_t>(index)]), area.reduced(4, 0),
                          juce::Justification::centredLeft, true);
    }
}

}  // namespace jamn::ui
