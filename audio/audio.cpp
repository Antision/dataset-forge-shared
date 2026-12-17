#include "audio.h"

#include <QAudioDecoder>
#include <QAudioFormat>
#include <QAudioSink>
#include <QBuffer>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QMediaDevices>
#include <QSettings>
#include <QUrl>
#include <QApplication>

#include <atomic>
#include <cmath>
#include <cstring>

namespace {

/*
 * The same configuration file as the preview window (exe is in the same directory as config.ini, which is convenient for users to modify directly).
 * The volume of preview is [preview] volume, and the master volume is [app] masterVolume.
 */
QString configFilePath()
{
    return QCoreApplication::applicationDirPath() + QStringLiteral("/config.ini");
}

/* -1 = Not loaded from configuration yet */
std::atomic<int> g_masterVolume{-1};

int loadMasterFromConfig()
{
    QSettings cfg(configFilePath(), QSettings::IniFormat);
    return qBound(0, cfg.value(QStringLiteral("app/masterVolume"), 70).toInt(), 100);
}

/*
 * Each Sound has a path: lazy creation, resident. Use different players for different sounds without interrupting each other
 * (Warning of the log. Another one comes in the middle of the sound, so the same one is replayed; batch sound effects with deduplication
 * The log warning sound will not be suppressed).
 *
 * Playback uses QAudioDecoder decomposed into PCM, normalized by peak value to close to full scale (up to +6dB),
 * Then feed QAudioSink directly - the master volume is still linearly scaled from 0..100%, but 100% with the rest
 * The program is the same. The upper limit of the volume of QMediaPlayer is unity (1.0), and the material itself has a margin.
 * Pulled to 100% it will still be on the lighter side.
 */
struct SoundPlayer {
    /* Decoded PCM (gained, float interleaved format is decodeFormat) */
    QByteArray pcm;
    QAudioFormat decodeFormat;
    bool decoding = false;
    bool ready = false;
    /* Someone wants to listen during the decoding process: play it once immediately after decoding (only the latest request will be played) */
    bool playWhenReady = false;
    /* sink is not permanent: each time it is played, it will be played separately, and it will be recycled after playing (see playDecoded) */
};

struct SoundEntry {
    appaudio::Sound kind;
    const char *file;
};

/* Sound table: one Sound one line. */
const SoundEntry kSoundTable[] = {
    { appaudio::Sound::DatasetSuccess, "vadim_makes_sound-modern-success-confirmation-notification-566072.mp3" },
    { appaudio::Sound::DatasetWarning, "vadim_makes_sound-soft-ui-warning-alert-1-614153.mp3" },
    { appaudio::Sound::Warning,        "universfield-warning-notification-199277.mp3" },
    { appaudio::Sound::Error,          "universfield-error-notification-012-132111.mp3" },
    { appaudio::Sound::SingleAction,   "dragon-studio-pop-402324.mp3" },
    { appaudio::Sound::BatchAction,    "dragon-studio-bubble-pop-406640.mp3" },
    { appaudio::Sound::NothingRemoved, "sfxmint-mahjong-04.mp3" },
};

constexpr int kSoundCount = int(appaudio::Sound::Count);

/*
 * Normalized target peak and gain ceiling. +6dB (2.0) is still too light in actual measurement: the peak value of the short sound effect is high,
 * The energy (RMS) is low, and peak normalization cannot save the "sounding light". Mention +12dB(4.0) to make quiet material
 * It also reaches the target peak value - the gain is calculated based on the peak value, and the result will always be <= kTargetPeak, without clipping.
 */
constexpr qreal kTargetPeak = 0.98;
constexpr qreal kMaxGain = 4.0;

int soundIndex(appaudio::Sound kind)
{
    const int i = int(kind);
    return (i >= 0 && i < kSoundCount) ? i : 0;
}

SoundPlayer &soundPlayer(appaudio::Sound kind)
{
    static SoundPlayer s_players[kSoundCount];
    return s_players[soundIndex(kind)];
}

/*
 * Material location: sounds in the exe directory first (the user can replace the file with the same name to change the sound effect, this is gi
 * reserved usage), and then fall back to qrc compiled into exe (there will not be only beep left without the material directory).
 */
QString soundSource(appaudio::Sound kind)
{
    const int i = soundIndex(kind);
    const QString local = QCoreApplication::applicationDirPath() + QStringLiteral("/sounds/")
                          + QString::fromLatin1(kSoundTable[i].file);
    if (QFileInfo::exists(local))
        return local;
    return QStringLiteral("qrc:/audio/sounds/") + QString::fromLatin1(kSoundTable[i].file);
}

/* Append the block of data given by the decoder into float interleaved samples (decodeFormat is taken from the first block) */
void appendBufferAsFloat(QByteArray &out, const QAudioBuffer &buf)
{
    const QAudioFormat f = buf.format();
    const int ch = f.channelCount();
    if (ch <= 0) return;

    const char *data = buf.constData<const char>();
    if (!data) return;
    const int samples = buf.frameCount() * ch;

    if (f.sampleFormat() == QAudioFormat::Float) {
        out.append(data, samples * int(sizeof(float)));
        return;
    }
    if (f.sampleFormat() == QAudioFormat::Int16) {
        const auto *in = reinterpret_cast<const qint16 *>(data);
        const int oldSize = out.size();
        out.resize(oldSize + samples * int(sizeof(float)));
        auto *dst = reinterpret_cast<float *>(out.data() + oldSize);
        for (int i = 0; i < samples; ++i)
            dst[i] = float(in[i]) / 32768.0f;
        return;
    }
    if (f.sampleFormat() == QAudioFormat::Int32) {
        const auto *in = reinterpret_cast<const qint32 *>(data);
        const int oldSize = out.size();
        out.resize(oldSize + samples * int(sizeof(float)));
        auto *dst = reinterpret_cast<float *>(out.data() + oldSize);
        for (int i = 0; i < samples; ++i)
            dst[i] = float(in[i]) / 2147483648.0f;
        return;
    }
    /* UInt8 and other formats: converted according to the midpoint */
    if (f.sampleFormat() == QAudioFormat::UInt8) {
        const auto *in = reinterpret_cast<const quint8 *>(data);
        const int oldSize = out.size();
        out.resize(oldSize + samples * int(sizeof(float)));
        auto *dst = reinterpret_cast<float *>(out.data() + oldSize);
        for (int i = 0; i < samples; ++i)
            dst[i] = (float(in[i]) - 128.0f) / 128.0f;
        return;
    }
}

/* Normalize by peak value (up to kMaxGain times), return whether it has been processed */
void normalizeInPlace(QByteArray &pcm)
{
    auto *samples = reinterpret_cast<float *>(pcm.data());
    const qsizetype count = pcm.size() / qsizetype(sizeof(float));
    if (count <= 0) return;

    float peak = 0.0f;
    for (qsizetype i = 0; i < count; ++i) {
        const float a = std::fabs(samples[i]);
        if (a > peak) peak = a;
    }
    if (peak <= 0.0001f) return;

    float gain = float(kTargetPeak / qreal(peak));
    if (gain > float(kMaxGain)) gain = float(kMaxGain);
    if (gain <= 1.001f) return;          // It’s already loud enough: don’t move to avoid amplifying the background noise

    for (qsizetype i = 0; i < count; ++i) {
        float v = samples[i] * gain;
        if (v > 1.0f) v = 1.0f;
        else if (v < -1.0f) v = -1.0f;
        samples[i] = v;
    }
}

void playDecoded(appaudio::Sound kind);

/* Lazy decoding: a sound is only decoded once, and the decoding remains in the permanent memory (dozens of KB) */
void ensureDecoded(appaudio::Sound kind)
{
    SoundPlayer &sp = soundPlayer(kind);
    if (sp.ready || sp.decoding)
        return;

    const QString source = soundSource(kind);
    if (!QFileInfo::exists(source)) {
        QApplication::beep();            // The material is not there: at least there is still a sound
        return;
    }

    sp.decoding = true;
    auto *decoder = new QAudioDecoder(QCoreApplication::instance());
    decoder->setSource(source.startsWith(QLatin1String("qrc"))
                           ? QUrl(source)
                           : QUrl::fromLocalFile(source));

    QObject::connect(decoder, &QAudioDecoder::bufferReady, decoder, [decoder, kind] {
        SoundPlayer &player = soundPlayer(kind);
        const QAudioBuffer buf = decoder->read();
        if (!player.decodeFormat.isValid() || player.pcm.isEmpty())
            player.decodeFormat = buf.format();
        appendBufferAsFloat(player.pcm, buf);
    });
    QObject::connect(decoder, &QAudioDecoder::finished, decoder,
                     [decoder, kind] {
        SoundPlayer &player = soundPlayer(kind);
        player.decoding = false;
        player.ready = !player.pcm.isEmpty();
        normalizeInPlace(player.pcm);
        decoder->deleteLater();
        if (player.playWhenReady) {
            player.playWhenReady = false;
            playDecoded(kind);
        }
    });
    QObject::connect(decoder, QOverload<QAudioDecoder::Error>::of(&QAudioDecoder::error),
                     decoder, [decoder, kind](QAudioDecoder::Error) {
        Q_UNUSED(decoder);
        SoundPlayer &player = soundPlayer(kind);
        player.decoding = false;
        player.playWhenReady = false;
        decoder->deleteLater();
        QApplication::beep();
    });
    decoder->start();
}

void playDecoded(appaudio::Sound kind)
{
    SoundPlayer &sp = soundPlayer(kind);
    if (!sp.ready || sp.pcm.isEmpty())
        return;

    QAudioDevice device = QMediaDevices::defaultAudioOutput();
    if (device.isNull())
        return;

    /*
     * Each time you play sink, let it play (IdleState) naturally and then recycle it.
     * Do not sync stop playing sink: old sink sync while still held by WASAPI backend
     * stop triggers the Qt Multimedia crash (0xC0000005). New sounds when played in rapid succession
     * It will briefly overlap with the old sound, and will be mixed and processed by the system, and will be insensitive to short sound effects.
     */
    auto *buffer = new QBuffer(QCoreApplication::instance());
    buffer->setData(sp.pcm);
    buffer->open(QIODevice::ReadOnly);

    auto *sink = new QAudioSink(device, sp.decodeFormat);
    sink->setVolume(appaudio::masterVolume() / 100.0);
    sink->start(buffer);

    QObject::connect(sink, &QAudioSink::stateChanged, sink,
                     [sink, buffer](QAudio::State state) {
        if (state == QAudio::IdleState || state == QAudio::StoppedState) {
            // Finished broadcasting: Recycle this article (at this time the backend no longer consumes it, it is safe to delete it)
            sink->deleteLater();
            buffer->deleteLater();
        }
    });
}

} // namespace

namespace appaudio {

int masterVolume()
{
    // The first read by two threads at the same time only counts it once, and all written in are valid values, so it is not worth locking for this.
    int v = g_masterVolume.load(std::memory_order_acquire);
    if (v < 0) {
        v = loadMasterFromConfig();
        g_masterVolume.store(v, std::memory_order_release);
    }
    return v;
}

void setMasterVolume(int percent)
{
    const int v = qBound(0, percent, 100);
    g_masterVolume.store(v, std::memory_order_release);
    QSettings cfg(configFilePath(), QSettings::IniFormat);
    cfg.setValue(QStringLiteral("app/masterVolume"), v);
}

void playSound(Sound kind)
{
    SoundPlayer &sp = soundPlayer(kind);
    if (sp.ready) {
        playDecoded(kind);
        return;
    }
    // Haven't solved it yet: remember "play as soon as you solve it", the decoding is very fast (short mp3 of dozens of KB)
    sp.playWhenReady = true;
    ensureDecoded(kind);
}

} // namespace appaudio
