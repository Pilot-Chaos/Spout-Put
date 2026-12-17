#include "versus/receiver/receive_settings.h"

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QStringList>

#include <algorithm>

#include "versus/ui/preset_store.h"

namespace versus::receiver {

namespace {

constexpr const char *kCardCountKey = "receive/cardCount";
constexpr const char *kGlobalBufferKey = "receive/globalBufferMs";

QJsonObject toJson(const ReceiveCardSettings &settings)
{
    QJsonObject object;
    object.insert(QStringLiteral("streamId"), QString::fromStdString(settings.streamId));
    object.insert(QStringLiteral("label"), QString::fromStdString(settings.label));
    object.insert(QStringLiteral("spoutName"), QString::fromStdString(settings.spoutName));
    object.insert(QStringLiteral("audioDeviceId"), QString::fromStdString(settings.audioDeviceId));
    object.insert(QStringLiteral("volume"), settings.volume);
    object.insert(QStringLiteral("mute"), settings.mute);
    object.insert(QStringLiteral("bufferMs"), settings.bufferMs);
    object.insert(QStringLiteral("splitFraction"), settings.splitFraction);
    object.insert(QStringLiteral("limitedRange"), settings.limitedRange);
    object.insert(QStringLiteral("alphaGain"), settings.alphaGain);
    object.insert(QStringLiteral("alphaLift"), settings.alphaLift);
    object.insert(QStringLiteral("senderPacksSbs"), settings.senderPacksSbs);
    object.insert(QStringLiteral("autoStart"), settings.autoStart);
    return object;
}

ReceiveCardSettings fromJson(const QJsonObject &object)
{
    ReceiveCardSettings settings;
    settings.streamId = object.value(QStringLiteral("streamId")).toString().toStdString();
    settings.label = object.value(QStringLiteral("label")).toString().toStdString();
    settings.spoutName = object.value(QStringLiteral("spoutName")).toString().toStdString();
    settings.audioDeviceId =
        object.value(QStringLiteral("audioDeviceId")).toString().toStdString();
    settings.volume = std::clamp(object.value(QStringLiteral("volume")).toInt(100), 0, 100);
    settings.mute = object.value(QStringLiteral("mute")).toBool(false);
    // Clamp on the way in: a hand-edited or older file must not push the shader out of its band.
    settings.bufferMs = std::clamp(object.value(QStringLiteral("bufferMs")).toInt(0), 0,
                                   ReceiveSettings::kMaxBufferMs);
    settings.splitFraction =
        std::clamp(object.value(QStringLiteral("splitFraction")).toDouble(0.500),
                   ReceiveSettings::kMinSplitFraction, ReceiveSettings::kMaxSplitFraction);
    settings.limitedRange = object.value(QStringLiteral("limitedRange")).toBool(true);
    settings.alphaGain = std::clamp(object.value(QStringLiteral("alphaGain")).toDouble(1.0), 0.0, 4.0);
    settings.alphaLift =
        std::clamp(object.value(QStringLiteral("alphaLift")).toDouble(0.0),
                   ReceiveSettings::kMinAlphaLift, ReceiveSettings::kMaxAlphaLift);
    // Absent means off: a card saved before this option existed must not start unpacking a stream
    // nobody said was packed.
    settings.senderPacksSbs = object.value(QStringLiteral("senderPacksSbs")).toBool(false);
    settings.autoStart = object.value(QStringLiteral("autoStart")).toBool(false);
    return settings;
}

}  // namespace

QString ReceiveSettings::cardKey(int index)
{
    return QStringLiteral("receive/card/%1").arg(index);
}

int ReceiveSettings::cardCount() const
{
    QSettings settings = ui::presets::uiSettings();
    const int stored = settings.value(QString::fromLatin1(kCardCountKey), kDefaultCardCount).toInt();
    return std::clamp(stored, 0, kMaxCardCount);
}

void ReceiveSettings::setCardCount(int count)
{
    QSettings settings = ui::presets::uiSettings();
    settings.setValue(QString::fromLatin1(kCardCountKey), std::clamp(count, 0, kMaxCardCount));
}

int ReceiveSettings::globalBufferMs() const
{
    QSettings settings = ui::presets::uiSettings();
    // 30 ms is the audio cushion's value, chosen to match by default; an explicit stored 0 still
    // means "no global floor" for anyone who wants it.
    const int stored = settings.value(QString::fromLatin1(kGlobalBufferKey),
                                      kDefaultGlobalBufferMs).toInt();
    return std::clamp(stored, 0, kMaxBufferMs);
}

void ReceiveSettings::setGlobalBufferMs(int ms)
{
    QSettings settings = ui::presets::uiSettings();
    settings.setValue(QString::fromLatin1(kGlobalBufferKey), std::clamp(ms, 0, kMaxBufferMs));
}

QString ReceiveSettings::maxWarningText() const
{
    if (!isAboveRecommended()) {
        return {};
    }
    return QStringLiteral("More than %1 receive cards: each one runs a worker process, a decoder and "
                          "a Spout sender.")
        .arg(kDefaultCardCount);
}

ReceiveCardSettings ReceiveSettings::card(int index) const
{
    if (index < 0 || index >= kMaxCardCount) {
        return {};
    }
    QSettings settings = ui::presets::uiSettings();
    const QByteArray stored = settings.value(cardKey(index)).toByteArray();
    if (stored.isEmpty()) {
        return {};
    }
    const QByteArray json = ui::presets::protectBytes(stored, true);
    if (json.isEmpty()) {
        // A blob written by another Windows account cannot be decrypted here. Defaults, not a throw:
        // the user sees an empty card and can re-enter the link.
        return {};
    }
    const QJsonDocument document = QJsonDocument::fromJson(json);
    if (!document.isObject()) {
        return {};
    }
    return fromJson(document.object());
}

void ReceiveSettings::setCard(int index, const ReceiveCardSettings &settings)
{
    if (index < 0 || index >= kMaxCardCount) {
        return;
    }
    const QByteArray json = QJsonDocument(toJson(settings)).toJson(QJsonDocument::Compact);
    const QByteArray protectedJson = ui::presets::protectBytes(json, false);
    if (protectedJson.isEmpty()) {
        qWarning("[ReceiveSettings] DPAPI encryption failed for card %d; keeping previous saved value",
                 index);
        return;
    }
    QSettings stored = ui::presets::uiSettings();
    stored.setValue(cardKey(index), protectedJson);
}

void ReceiveSettings::clear()
{
    QSettings settings = ui::presets::uiSettings();
    for (int index = 0; index < kMaxCardCount; ++index) {
        settings.remove(cardKey(index));
    }
    settings.remove(QString::fromLatin1(kCardCountKey));
    settings.remove(QString::fromLatin1(kGlobalBufferKey));
}

int ReceiveSettings::effectiveBufferMs(int globalMs, int perCardMs)
{
    const int global = std::clamp(globalMs, 0, kMaxBufferMs);
    const int perCard = std::clamp(perCardMs, 0, kMaxBufferMs);
    if (perCard == 0) {
        return global;
    }
    if (global == 0) {
        return perCard;
    }
    return std::max(global, perCard);
}

}  // namespace versus::receiver
