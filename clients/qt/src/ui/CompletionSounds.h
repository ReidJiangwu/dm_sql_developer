#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QJsonValue>
#include <QObject>
#include <QSettings>
#include <QStringList>

namespace CompletionSounds {

enum class Event { Command, Query, Compile, Test };

struct Preferences {
    bool enabled = true;
    QString sound;
    int thresholdSeconds = 0;
    int volumePercent = 30;
};

QString eventKey(Event event);
QStringList soundIds();
QString soundLabel(const QString& id);
Preferences defaults(Event event);
Preferences read(Event event);
void save(Event event, const Preferences& preferences, QSettings& settings);
QJsonObject toJson(const Preferences& preferences);
bool fromJson(Event event, const QJsonValue& value, Preferences* preferences);
bool shouldNotify(Event event, const Preferences& preferences, qint64 elapsedMs);
QByteArray scaledWave(const QByteArray& wave, int volumePercent);

class Player final : public QObject {
    Q_OBJECT
public:
    static Player& instance();
    ~Player() override;
    void notify(Event event, qint64 elapsedMs);
    void preview(const QString& sound, int volumePercent = 30);
signals:
    void playbackRequested(QString sound, int volumePercent);
private:
    Player();
    QHash<QString, QByteArray> sounds_;
    QByteArray playbackBuffer_;
};

} // namespace CompletionSounds
