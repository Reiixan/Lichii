// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2018 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "qt_common/discord/discord_impl.h"

#include <chrono>
#include <utility>

#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QString>
#include <QUrl>
#include <fmt/format.h>

#include "common/scm_rev.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/patch_manager.h"
#include "core/loader/loader.h"
#include "qt_common/util/game.h"

namespace DiscordRPC {

namespace {

// Inherited Eden Discord Application ID until a dedicated Lichii Discord Application ID is set.
constexpr char APPLICATION_ID[] = "1397286652128264252";

constexpr char DEFAULT_DISCORD_TEXT[] = "Lichii is an emulator for the Nintendo Switch";
constexpr char DEFAULT_DISCORD_IMAGE[] =
    "https://raw.githubusercontent.com/zortos293/Lichii/nx2/dist/lichii.png";

s64 CurrentUnixSeconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string EmulatorVersionText() {
    if (Common::g_build_version[0] == '\0') {
        return std::string{"Lichii"};
    }
    return fmt::format("Lichii {}", Common::g_build_version);
}

QString GetCoverSlug(const std::string& title) {
    static const QRegularExpression invalid_characters(QStringLiteral("[^a-z0-9-]"));
    static const QRegularExpression repeated_dashes(QStringLiteral("-{2,}"));
    static const QRegularExpression outer_dashes(QStringLiteral("^-|-$"));

    return QString::fromStdString(title)
        .normalized(QString::NormalizationForm_D)
        .toLower()
        .replace(QLatin1Char(' '), QLatin1Char('-'))
        .remove(invalid_characters)
        .replace(repeated_dashes, QStringLiteral("-"))
        .remove(outer_dashes);
}

QNetworkRequest MakeRequest(const QUrl& url) {
    QNetworkRequest request(url);
    request.setTransferTimeout(3000);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
    return request;
}

bool RequestSucceeded(const QNetworkReply& reply) {
    return reply.error() == QNetworkReply::NoError &&
           reply.attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200;
}

} // namespace

DiscordImpl::DiscordImpl(Core::System& system_) : system{system_}, ipc{APPLICATION_ID} {}

DiscordImpl::~DiscordImpl() {
    Pause();
}

void DiscordImpl::Pause() {
    CancelCoverRequest();
    game_id = 0;
    game_start = 0;
    game_title.clear();
    cover_title.clear();
    custom_title.clear();
    game_version.clear();
    cover_url.clear();
    idle_active = false;
    cover_requested = false;
    ipc.ClearActivity();
}

void DiscordImpl::CancelCoverRequest() {
    if (auto* reply = std::exchange(cover_reply, nullptr)) {
        QObject::disconnect(reply, nullptr, &network, nullptr);
        reply->abort();
        reply->deleteLater();
    }
}

void DiscordImpl::RequestCover() {
    const auto title_id = fmt::format("{:016X}", game_id);
    const QUrl name_url(
        QStringLiteral("https://raw.githubusercontent.com/mushymeow/eglantine-covers/main/%1.txt")
            .arg(QString::fromStdString(title_id)));
    cover_reply = network.get(MakeRequest(name_url));
    auto* const reply = cover_reply;

    QObject::connect(reply, &QNetworkReply::finished, &network, [this, reply, title_id] {
        if (cover_reply != reply) {
            reply->deleteLater();
            return;
        }
        cover_reply = nullptr;
        if (RequestSucceeded(*reply)) {
            const auto name = QString::fromUtf8(reply->readAll()).trimmed();
            if (!name.isEmpty()) {
                cover_title = name.toStdString();
                if (custom_title.empty()) {
                    game_title = cover_title;
                    PublishGameActivity();
                }
            }
        }
        reply->deleteLater();
        if (game_id != 0) {
            if (!Settings::values.airplane_mode.GetValue()) {
                RequestCommunityCover(title_id);
            } else {
                cover_requested = false;
            }
        }
    });
}

void DiscordImpl::RequestCommunityCover(std::string title_id) {
    const QUrl url(
        QStringLiteral("https://raw.githubusercontent.com/mushymeow/eglantine-covers/main/%1.png")
            .arg(QString::fromStdString(title_id)));
    cover_reply = network.head(MakeRequest(url));
    auto* const reply = cover_reply;

    QObject::connect(reply, &QNetworkReply::finished, &network, [this, reply, url] {
        if (cover_reply != reply) {
            reply->deleteLater();
            return;
        }
        cover_reply = nullptr;
        const bool succeeded = RequestSucceeded(*reply);
        reply->deleteLater();
        if (succeeded) {
            cover_url = url.toString().toStdString();
            PublishGameActivity();
        } else if (game_id != 0) {
            if (!Settings::values.airplane_mode.GetValue()) {
                RequestFallbackCover();
            } else {
                cover_requested = false;
            }
        }
    });
}

void DiscordImpl::RequestFallbackCover() {
    const auto slug = GetCoverSlug(cover_title);
    if (slug.isEmpty()) {
        return;
    }

    const QUrl url(
        QStringLiteral("https://raw.githubusercontent.com/eden-emulator/boxart/refs/heads/master/"
                       "img/%1.png")
            .arg(slug));
    cover_reply = network.head(MakeRequest(url));
    auto* const reply = cover_reply;

    QObject::connect(reply, &QNetworkReply::finished, &network, [this, reply, url] {
        if (cover_reply != reply) {
            reply->deleteLater();
            return;
        }
        cover_reply = nullptr;
        if (RequestSucceeded(*reply)) {
            cover_url = url.toString().toStdString();
            PublishGameActivity();
        } else if (Settings::values.airplane_mode.GetValue()) {
            cover_requested = false;
        }
        reply->deleteLater();
    });
}

void DiscordImpl::PublishGameActivity() {
    const std::string emulator = EmulatorVersionText();
    Ipc::Activity activity;
    activity.state = game_title;
    activity.details = game_version.empty()
                           ? fmt::format("Currently in game | {}", emulator)
                           : fmt::format("Version {} | {}", game_version, emulator);
    activity.large_image = cover_url.empty() ? DEFAULT_DISCORD_IMAGE : cover_url;
    activity.large_text = game_title;
    activity.small_image = DEFAULT_DISCORD_IMAGE;
    activity.small_text = emulator;
    activity.start_timestamp = game_start;
    activity.status_display_type = Ipc::StatusDisplayType::State;
    ipc.SetActivity(activity);
}

void DiscordImpl::PublishIdleActivity() {
    const std::string emulator = EmulatorVersionText();
    Ipc::Activity activity;
    activity.details = fmt::format("Currently not in game | {}", emulator);
    activity.large_image = DEFAULT_DISCORD_IMAGE;
    activity.large_text = DEFAULT_DISCORD_TEXT;
    activity.small_image = DEFAULT_DISCORD_IMAGE;
    activity.small_text = emulator;
    activity.start_timestamp = idle_start;
    activity.status_display_type = Ipc::StatusDisplayType::Name;
    ipc.SetActivity(activity);
}

void DiscordImpl::Update(s64 session_start) {
    if (!system.IsPoweredOn()) {
        CancelCoverRequest();
        game_id = 0;
        game_start = 0;
        game_title.clear();
        cover_title.clear();
        custom_title.clear();
        game_version.clear();
        cover_url.clear();
        cover_requested = false;
        if (!idle_active) {
            idle_start = CurrentUnixSeconds();
            idle_active = true;
            PublishIdleActivity();
        }
        return;
    }

    idle_active = false;
    const u64 program_id = system.GetApplicationProcessProgramID();
    const s64 effective_start =
        session_start > 0 ? session_start
                          : (game_id == program_id && game_start > 0 ? game_start
                                                                     : CurrentUnixSeconds());

    u64 loader_program_id = 0;
    const bool is_booted_program =
        system.GetAppLoader().ReadProgramId(loader_program_id) == Loader::ResultStatus::Success &&
        loader_program_id == program_id;

    std::string version;
    const FileSys::PatchManager patch_manager(program_id, system.GetFileSystemController(),
                                              system.GetContentProvider());
    if (is_booted_program) {
        version = system.GetAppLoader().ReadBootVersion(system);
    } else if (auto update_version = patch_manager.GetEnabledUpdateDisplayVersion(false)) {
        version = std::move(*update_version);
    } else {
        version = patch_manager.GetBaseDisplayVersion();
    }

    const auto new_custom_title = QtCommon::Game::ReadCustomTitle(program_id);
    if (game_id == program_id && game_start == effective_start &&
        custom_title == new_custom_title && game_version == version) {
        if (Settings::values.airplane_mode.GetValue()) {
            if (cover_reply != nullptr) {
                CancelCoverRequest();
                cover_requested = false;
            }
        } else if (!cover_requested && program_id != 0) {
            cover_requested = true;
            RequestCover();
        }
        return;
    }

    std::string title;
    if (is_booted_program) {
        if (system.GetAppLoader().ReadTitle(title) != Loader::ResultStatus::Success) {
            title.clear();
        }
    }
    if (const auto metadata = patch_manager.GetControlMetadata(); metadata.first != nullptr) {
        if (auto metadata_title = metadata.first->GetApplicationName(); !metadata_title.empty()) {
            title = std::move(metadata_title);
        }
    }
    if (title.empty()) {
        title = fmt::format("Nintendo Switch game ({:016X})", program_id);
    }

    CancelCoverRequest();
    game_id = program_id;
    game_start = effective_start;
    cover_title = std::move(title);
    custom_title = new_custom_title;
    game_title = custom_title.empty() ? cover_title : custom_title;
    game_version = std::move(version);
    cover_url.clear();
    cover_requested = false;

    PublishGameActivity();
    if (!Settings::values.airplane_mode.GetValue() && program_id != 0) {
        cover_requested = true;
        RequestCover();
    }
}

} // namespace DiscordRPC
