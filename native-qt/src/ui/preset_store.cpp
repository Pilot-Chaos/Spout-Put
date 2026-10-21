#include "versus/ui/preset_store.h"

#include <QJsonDocument>
#include <QJsonValue>

#ifdef _WIN32
#include <windows.h>
#include <wincrypt.h>
#endif

namespace versus::ui::presets {

namespace {

const QString kSettingsOrg = QStringLiteral("VDO.Ninja");
const QString kSettingsApp = QStringLiteral("Game Capture");
const QString kConnectionSlotCountKey = QStringLiteral("presets/connection/slotCount");
const QString kQualitySlotCountKey = QStringLiteral("presets/quality/slotCount");

QString dotSep()
{
    // U+00B7 MIDDLE DOT, spelled out so the source stays ASCII.
    return QString::fromUtf8("\xC2\xB7");
}

QJsonObject qualityToJson(const QualitySettings &quality)
{
    return QJsonObject{
        {QStringLiteral("resolution"), quality.resolution},
        {QStringLiteral("fps"), quality.fps},
        {QStringLiteral("bitratePresetKbps"), quality.bitratePresetKbps},
        {QStringLiteral("customBitrateKbps"), quality.customBitrateKbps},
        {QStringLiteral("encoderMode"), quality.encoderMode},
    };
}

QualitySettings qualityFromJson(const QJsonObject &json)
{
    QualitySettings quality;
    quality.resolution = json.value(QStringLiteral("resolution")).toString(quality.resolution);
    quality.fps = json.value(QStringLiteral("fps")).toInt(quality.fps);
    quality.bitratePresetKbps =
        json.value(QStringLiteral("bitratePresetKbps")).toInt(quality.bitratePresetKbps);
    quality.customBitrateKbps =
        json.value(QStringLiteral("customBitrateKbps")).toInt(quality.customBitrateKbps);
    quality.encoderMode =
        json.value(QStringLiteral("encoderMode")).toString(quality.encoderMode);
    return quality;
}

QByteArray encodePayload(const QByteArray &json)
{
    const QByteArray protectedBytes = protectBytes(json, false);
    const QByteArray payload = protectedBytes.isEmpty() ? json : protectedBytes;
    return payload.toBase64();
}

QByteArray decodePayload(const QByteArray &base64)
{
    const QByteArray raw = QByteArray::fromBase64(base64);
    if (raw.isEmpty()) return {};
    const QByteArray unprotected = protectBytes(raw, true);
    return unprotected.isEmpty() ? raw : unprotected;
}

QString qualitySummaryText(const QualitySettings &quality)
{
    return quality.resolution + QStringLiteral(" ") + dotSep() + QStringLiteral(" ") +
           QString::number(quality.fps) + QStringLiteral(" fps") + QStringLiteral(" ") +
           dotSep() + QStringLiteral(" ") + QString::number(quality.bitratePresetKbps) +
           QStringLiteral(" kbps");
}

}  // namespace

QSettings uiSettings()
{
    // Honor the default format so tests can redirect QSettings to an INI temp dir.
    return QSettings(QSettings::defaultFormat(), QSettings::UserScope, kSettingsOrg,
                     kSettingsApp);
}

QByteArray protectBytes(const QByteArray &input, bool decrypt)
{
#ifdef _WIN32
    if (input.isEmpty()) return {};
    DATA_BLOB source{static_cast<DWORD>(input.size()),
                     reinterpret_cast<BYTE *>(const_cast<char *>(input.constData()))};
    DATA_BLOB result{};
    const BOOL ok = decrypt
        ? CryptUnprotectData(&source, nullptr, nullptr, nullptr, nullptr,
                             CRYPTPROTECT_UI_FORBIDDEN, &result)
        : CryptProtectData(&source, L"Game Capture presets", nullptr, nullptr, nullptr,
                           CRYPTPROTECT_UI_FORBIDDEN, &result);
    if (!ok) return {};
    QByteArray bytes(reinterpret_cast<const char *>(result.pbData),
                     static_cast<int>(result.cbData));
    LocalFree(result.pbData);
    return bytes;
#else
    Q_UNUSED(input);
    Q_UNUSED(decrypt);
    return {};
#endif
}

QString slotKey(StoreKind kind, int slot)
{
    return (kind == StoreKind::Connection ? QStringLiteral("presets/connection/")
                                          : QStringLiteral("presets/quality/")) +
           QString::number(slot);
}

int slotCount(QSettings &settings, StoreKind kind)
{
    const bool connection = kind == StoreKind::Connection;
    const QString key = connection ? kConnectionSlotCountKey : kQualitySlotCountKey;
    const int fallback = connection ? kDefaultConnectionSlots : kQualitySlots;
    const int maximum = connection ? kMaxConnectionSlots : kMaxQualitySlots;
    bool ok = false;
    const int stored = settings.value(key, fallback).toInt(&ok);
    if (!ok) return fallback;
    return qBound(fallback, stored, maximum);
}

void setSlotCount(QSettings &settings, StoreKind kind, int count)
{
    const bool connection = kind == StoreKind::Connection;
    const QString key = connection ? kConnectionSlotCountKey : kQualitySlotCountKey;
    const int fallback = connection ? kDefaultConnectionSlots : kQualitySlots;
    const int maximum = connection ? kMaxConnectionSlots : kMaxQualitySlots;
    settings.setValue(key, qBound(fallback, count, maximum));
    settings.sync();
}

bool growSlots(QSettings &settings, StoreKind kind)
{
    const bool connection = kind == StoreKind::Connection;
    const int growth = connection ? kSlotGrowth : kQualitySlotGrowth;
    const int maximum = connection ? kMaxConnectionSlots : kMaxQualitySlots;
    const int current = slotCount(settings, kind);
    if (current >= maximum) return false;
    setSlotCount(settings, kind, current + growth);
    return true;
}

std::optional<ConnectionPreset> loadConnection(QSettings &settings, int slot)
{
    const QVariant stored = settings.value(slotKey(StoreKind::Connection, slot));
    if (!stored.isValid()) return std::nullopt;
    const QByteArray decoded = decodePayload(stored.toString().toLatin1());
    if (decoded.isEmpty()) return std::nullopt;
    return connectionFromJson(QJsonDocument::fromJson(decoded).object());
}

bool saveConnection(QSettings &settings, int slot, const ConnectionPreset &preset)
{
    const QByteArray json = QJsonDocument(connectionToJson(preset)).toJson(QJsonDocument::Compact);
    settings.setValue(slotKey(StoreKind::Connection, slot),
                      QString::fromLatin1(encodePayload(json)));
    settings.sync();
    return true;
}

std::optional<QualityPreset> loadQuality(QSettings &settings, int slot)
{
    const QVariant stored = settings.value(slotKey(StoreKind::Quality, slot));
    if (!stored.isValid()) return std::nullopt;
    const QByteArray decoded = decodePayload(stored.toString().toLatin1());
    if (decoded.isEmpty()) return std::nullopt;
    const QJsonObject json = QJsonDocument::fromJson(decoded).object();
    if (json.value(QStringLiteral("version")).toInt(-1) != 1) return std::nullopt;

    QualityPreset preset;
    preset.name = json.value(QStringLiteral("name")).toString();
    preset.quality = qualityFromJson(json);
    return preset;
}

bool saveQuality(QSettings &settings, int slot, const QualityPreset &preset)
{
    QJsonObject json = qualityToJson(preset.quality);
    json.insert(QStringLiteral("version"), 1);
    json.insert(QStringLiteral("name"), preset.name);
    settings.setValue(slotKey(StoreKind::Quality, slot),
                      QString::fromLatin1(encodePayload(
                          QJsonDocument(json).toJson(QJsonDocument::Compact))));
    settings.sync();
    return true;
}

void clearSlot(QSettings &settings, StoreKind kind, int slot)
{
    settings.remove(slotKey(kind, slot));
    settings.sync();
}

QString maskedPassword(const QString &password)
{
    if (password.isEmpty()) return {};
    return QString(QChar(0x2022)).repeated(3);
}

QJsonObject connectionToJson(const ConnectionPreset &preset)
{
    return QJsonObject{
        {QStringLiteral("version"), 1},
        {QStringLiteral("name"), preset.name},
        {QStringLiteral("stream"), preset.identity.stream},
        {QStringLiteral("room"), preset.identity.room},
        {QStringLiteral("password"), preset.identity.password},
        {QStringLiteral("label"), preset.identity.label},
        {QStringLiteral("audioSource"), preset.identity.audioSource},
        {QStringLiteral("includeMicrophone"), preset.identity.includeMicrophone},
        {QStringLiteral("microphoneDeviceId"), preset.identity.microphoneDeviceId},
        {QStringLiteral("quality"), qualityToJson(preset.quality)},
    };
}

std::optional<ConnectionPreset> connectionFromJson(const QJsonObject &json)
{
    if (json.value(QStringLiteral("version")).toInt(-1) != 1) return std::nullopt;

    ConnectionPreset preset;
    preset.name = json.value(QStringLiteral("name")).toString();
    preset.identity.stream = json.value(QStringLiteral("stream")).toString();
    preset.identity.room = json.value(QStringLiteral("room")).toString();
    preset.identity.password = json.value(QStringLiteral("password")).toString();
    preset.identity.label = json.value(QStringLiteral("label")).toString();
    preset.identity.audioSource =
        json.value(QStringLiteral("audioSource")).toString(preset.identity.audioSource);
    preset.identity.includeMicrophone =
        json.value(QStringLiteral("includeMicrophone")).toBool(preset.identity.includeMicrophone);
    preset.identity.microphoneDeviceId =
        json.value(QStringLiteral("microphoneDeviceId")).toString();
    preset.quality = qualityFromJson(json.value(QStringLiteral("quality")).toObject());
    return preset;
}

bool identityEquals(const IdentitySettings &a, const IdentitySettings &b) { return a == b; }

bool qualityEquals(const QualitySettings &a, const QualitySettings &b) { return a == b; }

ChipState chipState(const std::optional<ConnectionPreset> &active, int overrideSlot,
                    const IdentitySettings &currentIdentity,
                    const QualitySettings &currentQuality,
                    const std::optional<QualitySettings> &overrideValues,
                    const QString &overrideName)
{
    ChipState state;
    if (active) state.connectionName = active->name;

    if (overrideSlot >= 0 && overrideValues.has_value()) {
        state.qualityName = overrideName;
        state.qualityDirty = !qualityEquals(currentQuality, *overrideValues);
    } else if (active) {
        if (qualityEquals(currentQuality, active->quality)) {
            state.qualityName.clear();
        } else {
            state.qualityName = QStringLiteral("Custom quality");
            state.qualityDirty = true;
        }
    }

    if (active) state.identityDirty = !identityEquals(currentIdentity, active->identity);
    return state;
}

QString qualityChipText(const ChipState &state, int overrideSlot)
{
    Q_UNUSED(overrideSlot);
    return state.qualityName;
}

QString presetSummary(const ConnectionPreset &preset)
{
    const QString target =
        preset.identity.room.isEmpty() ? preset.identity.stream : preset.identity.room;
    return target + QStringLiteral(" ") + dotSep() + QStringLiteral(" ") +
           qualitySummaryText(preset.quality);
}

QString saveDialogSummary(const ConnectionPreset &preset)
{
    return QStringLiteral("quality: ") + qualitySummaryText(preset.quality);
}

QString goingLiveText(const ChipState &state, const QString &roomOrStream)
{
    if (state.connectionName.isEmpty()) return QStringLiteral("Room: ") + roomOrStream;

    QString text = QStringLiteral("Going live as ") + state.connectionName;
    if (!state.qualityName.isEmpty()) {
        text += QStringLiteral(" ") + dotSep() + QStringLiteral(" ") + state.qualityName;
    }
    if (state.identityDirty || state.qualityDirty) text += QStringLiteral(" *");
    return text;
}

}  // namespace versus::ui::presets
