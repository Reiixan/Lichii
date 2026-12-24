// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2018 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include <QNetworkAccessManager>

#include "qt_common/discord/discord.h"
#include "qt_common/discord/ipc/discord_ipc.h"

class QNetworkReply;

namespace Core {
class System;
}

namespace DiscordRPC {

class DiscordImpl : public DiscordInterface {
public:
    explicit DiscordImpl(Core::System& system_);
    ~DiscordImpl() override;

    void Pause() override;
    void Update(s64 session_start = 0) override;

private:
    void CancelCoverRequest();
    void RequestCover();
    void RequestCommunityCover(std::string title_id);
    void RequestFallbackCover();
    void PublishGameActivity();
    void PublishIdleActivity();

    Core::System& system;
    Ipc::Client ipc;
    QNetworkAccessManager network;
    QNetworkReply* cover_reply{};
    std::string game_title;
    std::string cover_title;
    std::string custom_title;
    std::string game_version;
    std::string cover_url;
    u64 game_id{};
    s64 game_start{};
    s64 idle_start{};
    bool idle_active{false};
    bool cover_requested{false};
};

} // namespace DiscordRPC
