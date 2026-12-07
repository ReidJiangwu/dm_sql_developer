#include "../src/ui/CompletionSounds.h"

#include <QCoreApplication>
#include <QFile>
#include <QTemporaryDir>
#include <QtEndian>

#include <iostream>
#include <stdexcept>

static void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

int main(int argc, char** argv) {
    QCoreApplication application(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("GzydTest"));
    QCoreApplication::setApplicationName(QStringLiteral("CompletionSoundsTest"));
    QTemporaryDir directory;
    if (!directory.isValid()) return 1;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, directory.path());
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, directory.path());
    using namespace CompletionSounds;
    try {
        require(shouldNotify(Event::Command, defaults(Event::Command), 0), "Command completion default was disabled.");
        const QStringList importedSounds{QStringLiteral("guzheng"), QStringLiteral("singing-bowl"),
            QStringLiteral("kalimba"), QStringLiteral("celesta"), QStringLiteral("marimba"),
            QStringLiteral("electric-piano"), QStringLiteral("glass-harp"),
            QStringLiteral("bamboo-raindrops"), QStringLiteral("harp"), QStringLiteral("cloud-pulse")};
        require(soundIds() == importedSounds
                && read(Event::Command).sound == importedSounds.first()
                && soundLabel(importedSounds.first()) == QStringLiteral("01 古筝清韵"),
            "The new sound order or Command default changed.");
        for (const auto event : {Event::Query, Event::Compile, Event::Test}) {
            const auto preferences = defaults(event);
            const qint64 boundary = qint64(preferences.thresholdSeconds) * 1000;
            require(!shouldNotify(event, preferences, boundary - 1)
                    && !shouldNotify(event, preferences, boundary)
                    && shouldNotify(event, preferences, boundary + 1), "Elapsed threshold was not strictly greater.");
        }
        auto& player = Player::instance();
        QObject::disconnect(&player, &Player::playbackRequested, &player, nullptr);
        QStringList requests;
        QList<int> volumes;
        QObject::connect(&player, &Player::playbackRequested, &application,
            [&](const QString& sound, int volume) { requests.append(sound); volumes.append(volume); });
        for (const QString& id : soundIds()) {
            QFile file(QStringLiteral(":/sounds/%1.wav").arg(id));
            require(file.open(QIODevice::ReadOnly), "A builtin sound was missing from the resource bundle.");
            const QByteArray bytes = file.readAll();
            require(bytes.size() > 44 && bytes.startsWith("RIFF") && bytes.mid(8, 4) == "WAVE"
                    && bytes.mid(12, 4) == "fmt " && bytes.mid(20, 2) == QByteArray("\x01\x00", 2),
                "A builtin sound was not a PCM wave file.");
            player.preview(id);
            require(requests.last() == id && volumes.last() == 30, "Preview requested the wrong sound or default volume.");
            require(scaledWave(bytes, 100) == bytes, "Full volume changed the original sound.");
            const auto quiet = scaledWave(bytes, 50);
            const auto silent = scaledWave(bytes, 0);
            require(quiet.size() == bytes.size() && silent.size() == bytes.size()
                    && quiet.left(44) == bytes.left(44) && silent.left(44) == bytes.left(44),
                "Changing volume damaged the built-in wave metadata.");
            for (qsizetype offset = 44; offset + 2 <= bytes.size(); offset += 2) {
                const int original = qFromLittleEndian<qint16>(bytes.constData() + offset);
                require(qFromLittleEndian<qint16>(quiet.constData() + offset) == original / 2
                        && qFromLittleEndian<qint16>(silent.constData() + offset) == 0,
                    "Volume did not attenuate positive and negative PCM samples or mute fully.");
            }
            player.preview(id, 25);
            require(volumes.last() == 25, "Preview ignored the unsaved volume.");
            for (const auto event : {Event::Command, Event::Query, Event::Compile, Event::Test}) {
                auto preferences = defaults(event);
                preferences.sound = id;
                preferences.volumePercent = 35;
                Preferences imported;
                require(fromJson(event, toJson(preferences), &imported)
                        && imported.enabled && imported.sound == id
                        && imported.thresholdSeconds == preferences.thresholdSeconds && imported.volumePercent == 35,
                    "Sound preferences did not survive JSON exchange.");
            }
        }
        QSettings settings;
        requests.clear();
        player.notify(Event::Command, 0);
        require(requests == QStringList{QStringLiteral("guzheng")},
            "Command completion did not request the new default sound.");
        auto command = defaults(Event::Command);
        command.sound = QStringLiteral("cloud-pulse");
        command.volumePercent = 40;
        save(Event::Command, command, settings);
        player.notify(Event::Command, 0);
        require(requests == QStringList({QStringLiteral("guzheng"), QStringLiteral("cloud-pulse")}),
            "Command completion did not request the newly configured sound.");
        require(volumes.last() == 40 && read(Event::Command).volumePercent == 40
                && read(Event::Query).volumePercent == 30,
            "Saved event volume was ignored or changed a different event.");
        command.volumePercent = 0;
        save(Event::Command, command, settings);
        player.notify(Event::Command, 0);
        require(requests.size() == 2, "A muted completion still requested playback.");
        player.preview(command.sound, 0);
        require(volumes.last() == 0, "Muted preview did not request silence.");
        command.volumePercent = 100;
        command.sound = QStringLiteral("chime");
        save(Event::Command, command, settings);
        require(read(Event::Command).sound == QStringLiteral("guzheng"),
            "A removed Command sound did not fall back to Guzheng.");
        auto preferences = defaults(Event::Query);
        preferences.sound = QStringLiteral("cloud-pulse");
        preferences.thresholdSeconds = 7;
        save(Event::Query, preferences, settings);
        requests.clear();
        player.notify(Event::Query, 7000);
        player.notify(Event::Query, 7001);
        require(requests == QStringList{QStringLiteral("cloud-pulse")}, "Configured query threshold or selected sound was ignored.");
        preferences.enabled = false;
        save(Event::Query, preferences, settings);
        player.notify(Event::Query, 60000);
        require(requests.size() == 1 && read(Event::Command).enabled && read(Event::Compile).enabled,
            "Disabling query sound changed another event or still requested playback.");
        Preferences imported;
        for (const QString& oldId : {QStringLiteral("ding"), QStringLiteral("chime"), QStringLiteral("rising")}) {
            auto oldSettings = toJson({false, oldId, 7});
            require(fromJson(Event::Query, oldSettings, &imported)
                    && imported.sound == QStringLiteral("kalimba") && !imported.enabled
                    && imported.thresholdSeconds == 7,
                "Importing a removed sound did not preserve the other preferences.");
            QFile removed(QStringLiteral(":/sounds/%1.wav").arg(oldId));
            require(!removed.exists(), "A removed sound is still embedded.");
        }
        require(fromJson(Event::Compile, QJsonValue(QJsonValue::Undefined), &imported)
                && imported.thresholdSeconds == 10, "An older settings file did not receive compile defaults.");
        require(fromJson(Event::Test, QJsonValue(QJsonValue::Undefined), &imported)
                && imported.thresholdSeconds == 60 && imported.enabled,
            "An older settings file did not receive Test Window defaults.");
        auto legacy = toJson(defaults(Event::Query));
        legacy.remove(QStringLiteral("volumePercent"));
        require(fromJson(Event::Query, legacy, &imported) && imported.volumePercent == 30,
            "An older settings file without volume did not receive the default volume.");
        for (const QJsonValue& value : {QJsonValue(-1), QJsonValue(101), QJsonValue(0.5),
                QJsonValue(QStringLiteral("50")), QJsonValue(true), QJsonValue(QJsonValue::Null)}) {
            auto invalid = legacy;
            invalid.insert(QStringLiteral("volumePercent"), value);
            require(!fromJson(Event::Query, invalid, &imported), "An invalid sound volume was imported.");
        }
        for (const int volume : {0, 100}) {
            auto boundary = legacy;
            boundary.insert(QStringLiteral("volumePercent"), volume);
            require(fromJson(Event::Query, boundary, &imported) && imported.volumePercent == volume,
                "A valid volume boundary was rejected.");
        }
        settings.setValue(QStringLiteral("settings/completionSounds/query/volumePercent"), -1);
        require(read(Event::Query).volumePercent == 30, "Invalid stored volume did not use the default.");
        settings.remove(QStringLiteral("settings/completionSounds/query/volumePercent"));
        require(read(Event::Query).volumePercent == 30, "Missing stored volume did not use the default.");
        require(scaledWave(QByteArray("invalid"), 50).isEmpty()
                && scaledWave(QByteArray("RIFF\xff\xff\xff\xffWAVEdata\xff\xff\xff\xff", 20), 50).isEmpty(),
            "Invalid or truncated wave data was accepted.");
        preferences = defaults(Event::Test);
        preferences.sound = QStringLiteral("kalimba");
        preferences.thresholdSeconds = 90;
        save(Event::Test, preferences, settings);
        requests.clear();
        player.notify(Event::Test, 90000);
        player.notify(Event::Test, 90001);
        require(requests == QStringList{QStringLiteral("kalimba")},
            "Configured Test Window threshold or sound was ignored.");
        preferences.enabled = false;
        save(Event::Test, preferences, settings);
        player.notify(Event::Test, 120000);
        require(requests.size() == 1 && read(Event::Compile).enabled,
            "Disabling Test Window sound changed another event or still requested playback.");
        for (const QJsonValue& value : {QJsonValue(0), QJsonValue(3601), QJsonValue(1.5), QJsonValue(QStringLiteral("5"))}) {
            auto object = toJson(defaults(Event::Query));
            object.insert(QStringLiteral("thresholdSeconds"), value);
            require(!fromJson(Event::Query, object, &imported), "An invalid threshold was accepted.");
        }
        auto object = toJson(defaults(Event::Query));
        object.insert(QStringLiteral("sound"), QStringLiteral("missing"));
        require(!fromJson(Event::Query, object, &imported), "An unknown builtin sound was accepted.");
        object = toJson(defaults(Event::Query));
        object.insert(QStringLiteral("enabled"), QStringLiteral("false"));
        require(!fromJson(Event::Query, object, &imported), "An invalid sound switch was accepted.");
        std::cout << "COMPLETION_SOUNDS=PASS\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
