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
 * 和 preview 窗口同一份配置文件(exe 同目录 config.ini,方便用户直接改)。
 * preview 的音量在 [preview] volume,主音量放 [app] masterVolume。
 */
QString configFilePath()
{
    return QCoreApplication::applicationDirPath() + QStringLiteral("/config.ini");
}

/* -1 = 还没从配置里加载过 */
std::atomic<int> g_masterVolume{-1};

int loadMasterFromConfig()
{
    QSettings cfg(configFilePath(), QSettings::IniFormat);
    return qBound(0, cfg.value(QStringLiteral("app/masterVolume"), 70).toInt(), 100);
}

/*
 * 每个 Sound 一条通路:懒创建、常驻。不同声音用不同的播放器,互不打断
 * (日志的 Warning 响到一半又来一条,就重播同一条;去重的批量音效
 *  不会把日志的警告音顶掉)。
 *
 * 播放不再走 QMediaPlayer:它的音量上限是 unity(1.0),而素材本身都带
 * 余量(提示音的峰值比别的程序的小一截),于是"拉到 100%"听起来仍然偏轻。
 * 现在第一次用到某条声音时用 QAudioDecoder 解成 PCM,按峰值归一化到接近
 * 满刻度(最多 +6dB),再直接喂 QAudioSink —— 主音量仍然是 0..100% 的线性
 * 缩放,但 100% 至少和别的程序一样响。
 */
struct SoundPlayer {
    /* 解码出来的 PCM(已做增益,float 交错格式即 decodeFormat) */
    QByteArray pcm;
    QAudioFormat decodeFormat;
    bool decoding = false;
    bool ready = false;
    /* 解码过程中有人要听:解完立刻播一次(只播最新的一次请求) */
    bool playWhenReady = false;
    /* sink 不常驻:每次播放各起各的,播完自己回收(见 playDecoded) */
};

struct SoundEntry {
    appaudio::Sound kind;
    const char *file;
};

/* 声音表:一种 Sound 一行。 */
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
 * 归一化的目标峰值与增益上限。+6dB(2.0)实测仍然偏轻:短促音效峰值高、
 * 能量(RMS)低,峰值归一化救不了"听起来轻"。提到 +12dB(4.0)让安静素材
 * 也顶到目标峰值 —— 增益按峰值算,结果永远 <= kTargetPeak,不会削波。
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
 * 素材位置:先 exe 目录的 sounds\(用户可以替换同名文件换音效,这是 gi 一直
 * 保留的用法),再回落到编进 exe 的 qrc(没有素材目录也不会只剩 beep)。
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

/* 把解码器给出的一块数据追加成 float 交错样本(decodeFormat 取自第一块) */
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
    /* UInt8 等其它格式:按中点折算 */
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

/* 按峰值归一化(最多 kMaxGain 倍),返回是否处理过 */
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
    if (gain <= 1.001f) return;          // 本来就够响:不动,免得放大底噪

    for (qsizetype i = 0; i < count; ++i) {
        float v = samples[i] * gain;
        if (v > 1.0f) v = 1.0f;
        else if (v < -1.0f) v = -1.0f;
        samples[i] = v;
    }
}

void playDecoded(appaudio::Sound kind);

/* 懒解码:一条声音只解一次,解完常驻内存(几十 KB 一条) */
void ensureDecoded(appaudio::Sound kind)
{
    SoundPlayer &sp = soundPlayer(kind);
    if (sp.ready || sp.decoding)
        return;

    const QString source = soundSource(kind);
    if (!QFileInfo::exists(source)) {
        QApplication::beep();            // 素材不在:至少还有个响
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
     * 每次播放各起各的 sink,让它自然播完(IdleState)自己回收。
     * 绝不打断正在响的 sink —— 2026-12-07 01:31 实测:拖图入队的提示音
     * "stop 旧的 + deleteLater + 建新的"这条路径,在旧 sink 还被 WASAPI
     * 后端消化时同步 stop 会把进程直接带崩(abort_trace.log 里
     * playNotifySound -> playDecoded -> Qt Multimedia 的 0xC0000005,
     * 表现就是程序静默消失,连崩溃框都没有)。
     * 连续快速播放时新声音会叠在旧声音上一小截,OS 混音,短音效无感;
     * 换来的是不再有任何"销毁播放中的音频对象"的风险路径。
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
            // 播完了:回收本条(此时后端已经不再消费它,删除是安全的)
            sink->deleteLater();
            buffer->deleteLater();
        }
    });
}

} // namespace

namespace appaudio {

int masterVolume()
{
    // 两个线程同时首读也只是各算一遍,写进去的都是有效值,不值得为此上锁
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
    // 还没解过:记一个"解完就播",解码很快(几十 KB 的短 mp3)
    sp.playWhenReady = true;
    ensureDecoded(kind);
}

} // namespace appaudio
