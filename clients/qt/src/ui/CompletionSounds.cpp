#include "CompletionSounds.h"

#include <QFile>
#include <QResource>
#include <QtEndian>
#include <algorithm>
#include <array>
#include <windows.h>
#include <mmsystem.h>

static void initializeCompletionSounds() {
    Q_INIT_RESOURCE(completion_sounds);
}

namespace CompletionSounds {

namespace {
struct Sound {
    QString id;
    QString label;
};

const auto& catalog() {
    static const std::array sounds{
        Sound{QStringLiteral("guzheng"), QStringLiteral("01 古筝清韵")},
        Sound{QStringLiteral("singing-bowl"), QStringLiteral("02 颂钵禅音")},
        Sound{QStringLiteral("kalimba"), QStringLiteral("03 拇指琴露珠")},
        Sound{QStringLiteral("celesta"), QStringLiteral("04 钢片琴星光")},
        Sound{QStringLiteral("marimba"), QStringLiteral("05 马林巴暖木")},
        Sound{QStringLiteral("electric-piano"), QStringLiteral("06 电钢和弦")},
        Sound{QStringLiteral("glass-harp"), QStringLiteral("07 玻璃竖琴")},
        Sound{QStringLiteral("bamboo-raindrops"), QStringLiteral("08 雨滴竹筒")},
        Sound{QStringLiteral("harp"), QStringLiteral("09 竖琴涟漪")},
        Sound{QStringLiteral("cloud-pulse"), QStringLiteral("10 云端脉冲")},
    };
    return sounds;
}
} // namespace

QString eventKey(Event event) {
    switch (event) {
    case Event::Command: return QStringLiteral("command");
    case Event::Query: return QStringLiteral("query");
    case Event::Compile: return QStringLiteral("compile");
    case Event::Test: return QStringLiteral("test");
    }
    return {};
}

QStringList soundIds() {
    QStringList ids;
    for (const auto& sound : catalog()) ids.append(sound.id);
    return ids;
}

QString soundLabel(const QString& id) {
    for (const auto& sound : catalog()) {
        if (sound.id == id) return sound.label;
    }
    return {};
}

Preferences defaults(Event event) {
    switch (event) {
    case Event::Command: return {true, catalog().front().id, 0};
    case Event::Query: return {true, QStringLiteral("kalimba"), 5};
    case Event::Compile: return {true, QStringLiteral("cloud-pulse"), 10};
    case Event::Test: return {true, QStringLiteral("singing-bowl"), 60};
    }
    return {};
}

Preferences read(Event event) {
    const QSettings settings;
    Preferences result = defaults(event);
    const QString prefix = QStringLiteral("settings/completionSounds/") + eventKey(event) + u'/';
    result.enabled = settings.value(prefix + QStringLiteral("enabled"), result.enabled).toBool();
    const QString sound = settings.value(prefix + QStringLiteral("sound"), result.sound).toString();
    if (!soundLabel(sound).isEmpty()) result.sound = sound;
    bool valid = false;
    const int seconds = settings.value(prefix + QStringLiteral("thresholdSeconds"),
        result.thresholdSeconds).toString().toInt(&valid);
    if (event != Event::Command && valid && seconds >= 1 && seconds <= 3600) result.thresholdSeconds = seconds;
    const int volume = settings.value(prefix + QStringLiteral("volumePercent"),
        result.volumePercent).toString().toInt(&valid);
    if (valid && volume >= 0 && volume <= 100) result.volumePercent = volume;
    return result;
}

void save(Event event, const Preferences& preferences, QSettings& settings) {
    const QString prefix = QStringLiteral("settings/completionSounds/") + eventKey(event) + u'/';
    settings.setValue(prefix + QStringLiteral("enabled"), preferences.enabled);
    settings.setValue(prefix + QStringLiteral("sound"), preferences.sound);
    settings.setValue(prefix + QStringLiteral("volumePercent"), std::clamp(preferences.volumePercent, 0, 100));
    if (event != Event::Command) settings.setValue(prefix + QStringLiteral("thresholdSeconds"), preferences.thresholdSeconds);
}

QJsonObject toJson(const Preferences& preferences) {
    return {{QStringLiteral("enabled"), preferences.enabled},
        {QStringLiteral("sound"), preferences.sound},
        {QStringLiteral("thresholdSeconds"), preferences.thresholdSeconds},
        {QStringLiteral("volumePercent"), preferences.volumePercent}};
}

bool fromJson(Event event, const QJsonValue& value, Preferences* preferences) {
    *preferences = defaults(event);
    if (value.isUndefined()) return true;
    if (!value.isObject()) return false;
    const QJsonObject object = value.toObject();
    const auto enabled = object.value(QStringLiteral("enabled"));
    const auto sound = object.value(QStringLiteral("sound"));
    const auto seconds = object.value(QStringLiteral("thresholdSeconds"));
    const auto volume = object.value(QStringLiteral("volumePercent"));
    if (!volume.isUndefined() && (!volume.isDouble() || volume.toDouble() != volume.toInt()
            || volume.toInt() < 0 || volume.toInt() > 100)) return false;
    const QString soundId = sound.toString();
    // Keep settings exported before the old WAV files were removed importable.
    const bool removedSound = soundId == QStringLiteral("ding")
        || soundId == QStringLiteral("chime") || soundId == QStringLiteral("rising");
    if (!enabled.isBool() || !sound.isString() || (!removedSound && soundLabel(soundId).isEmpty())
        || !seconds.isDouble() || seconds.toDouble() != seconds.toInt()
        || (event == Event::Command ? seconds.toInt() != 0 : seconds.toInt() < 1 || seconds.toInt() > 3600)) return false;
    *preferences = {enabled.toBool(), removedSound ? preferences->sound : soundId, seconds.toInt(),
        volume.isUndefined() ? preferences->volumePercent : volume.toInt()};
    return true;
}

bool shouldNotify(Event event, const Preferences& preferences, qint64 elapsedMs) {
    return preferences.enabled && preferences.volumePercent > 0 && elapsedMs >= 0
        && (event == Event::Command || elapsedMs > qint64(preferences.thresholdSeconds) * 1000);
}

Player& Player::instance() {
    static Player player;
    return player;
}

QByteArray scaledWave(const QByteArray& wave, int volumePercent) {
    // Built-in sounds are 16-bit PCM. Preserve RIFF metadata and scale only
    // sample data, without changing an output device or another application's volume.
    if (wave.size() < 12 || !wave.startsWith("RIFF") || wave.mid(8, 4) != "WAVE") return {};
    qsizetype dataOffset = -1;
    qsizetype dataSize = 0;
    bool pcm16 = false;
    for (qsizetype offset = 12; offset + 8 <= wave.size();) {
        const quint32 size = qFromLittleEndian<quint32>(wave.constData() + offset + 4);
        const qsizetype start = offset + 8;
        if (size > quint64(wave.size() - start)) return {};
        const auto id = wave.mid(offset, 4);
        if (id == "fmt " && size >= 16) {
            pcm16 = qFromLittleEndian<quint16>(wave.constData() + start) == 1
                && qFromLittleEndian<quint16>(wave.constData() + start + 14) == 16;
        } else if (id == "data") {
            dataOffset = start;
            dataSize = size;
        }
        offset = start + size + (size & 1);
    }
    if (!pcm16 || dataOffset < 0 || dataSize % 2 != 0) return {};
    const int volume = std::clamp(volumePercent, 0, 100);
    if (volume == 100) return wave;
    QByteArray result = wave;
    char* samples = result.data() + dataOffset;
    for (qsizetype i = 0; i < dataSize; i += 2) {
        const qint16 sample = qFromLittleEndian<qint16>(samples + i);
        qToLittleEndian<qint16>(qint16(int(sample) * volume / 100), samples + i);
    }
    return result;
}

Player::Player() {
    initializeCompletionSounds();
    for (const auto& sound : catalog()) {
        QFile file(QStringLiteral(":/sounds/%1.wav").arg(sound.id));
        if (file.open(QIODevice::ReadOnly)) sounds_.insert(sound.id, file.readAll());
    }
    connect(this, &Player::playbackRequested, this, [this](const QString& sound, int volume) {
        const auto audio = sounds_.constFind(sound);
        if (audio == sounds_.cend() || audio->isEmpty()) return;
        // Stop before replacing the memory backing an asynchronous PlaySound.
        PlaySoundA(nullptr, nullptr, 0);
        playbackBuffer_ = scaledWave(*audio, volume);
        if (volume > 0 && !playbackBuffer_.isEmpty())
            PlaySoundA(playbackBuffer_.constData(), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
    });
}

Player::~Player() { PlaySoundA(nullptr, nullptr, 0); }

void Player::notify(Event event, qint64 elapsedMs) {
    const Preferences preferences = read(event);
    if (shouldNotify(event, preferences, elapsedMs)) emit playbackRequested(preferences.sound, preferences.volumePercent);
}

void Player::preview(const QString& sound, int volumePercent) {
    if (!soundLabel(sound).isEmpty()) emit playbackRequested(sound, std::clamp(volumePercent, 0, 100));
}

} // namespace CompletionSounds
