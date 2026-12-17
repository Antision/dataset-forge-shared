#ifndef AUDIO_H
#define AUDIO_H

/*
 * audio - Program level prompt tone + master volume (shared by both projects).
 *
 * One sound and one channel, each throttled and separated by level; both projects share the same set of implementations.
 *
 * The consumer must add `QT += multimedia` (accompanied by QAudioDecoder/QAudioSink) to .pro,
 * Otherwise the link fails.
 *
 * The sound effect materials are compiled into qrc (common/audio/sounds.qrc, about 290 KB) and do not depend on the build time.
 * exe directory; a backup lookup in `<exe dir>/sounds/` is retained for compatibility with old deployments.
 *
 * The master volume stores exe in the same directory as config.ini [app] masterVolume (0..100, default 70),
 * It is consistent with the original location and key name of gallery_info, and the user's existing configuration will continue to take effect.
 */

#include <QString>

class QWidget;

namespace appaudio {

/*
 * Prompt tone grouping (each one is an independent QMediaPlayer, without interrupting each other).
 *
 * Only the two items (Warning/Error) used by the log window are the requirements of tqe; the rest are the original ones of gi
 * Training set/duplication feedback. Put into the same enumeration, the two projects share a table, and "the same item" will not appear
 * Sound Two Files" history.
 */
enum class Sound {
    DatasetSuccess,   // Training set: Image enqueue (drag/monitor to new export) - modern success
    DatasetWarning,   // Training set: Warning - soft-ui warning
    Warning,          // Log window: Warning —— universfield warning notification
    Error,            // Log window: Error —— universfield error notification
    SingleAction,     // Deduplication: Only process the current pair - dragon-studio pop
    BatchAction,      // Deduplication: Press to select multiple pairs for batch processing - dragon-studio bubble pop
    NothingRemoved,   // Remove duplicates: auto remove None of the pairs have been removed - sfxmint mahjong
    Count             // Sentinel (not a voice)
};

/* 0..100 (default 70; read once from config.ini for the first time, and then cache it) */
int  masterVolume();
/* Update cache and immediately write back config.ini */
void setMasterVolume(int percent);

/*
 * Play a prompt sound (non-blocking; repeated calls of the same sound will interrupt the replay of the previous one).
 * Volume = master volume; if the material is missing or the multimedia backend cannot be started, QApplication::beep() will be returned.
 * It can only be adjusted in the main thread (internally it is QMediaPlayer).
 */
void playSound(Sound kind);

} // namespace appaudio

#endif // AUDIO_H
