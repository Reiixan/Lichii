// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: Copyright 2017 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <QFutureWatcher>
#include "lichii/multiplayer/validation.h"
#include "lichii/spotlight/dialog.h"

namespace Ui {
class DirectConnect;
}

namespace Multiplayer {
class RoomForm;
}

namespace Core {
class System;
}

class DirectConnectWindow : public Spotlight::Dialog {
    Q_OBJECT

public:
    explicit DirectConnectWindow(Core::System& system_, QWidget* parent = nullptr);
    ~DirectConnectWindow();

    void RetranslateUi();
    void PrepareForShow();

signals:
    /**
     * Signalled by this widget when it is closing itself and destroying any state such as
     * connections that it might have.
     */
    void Closed();
    void SaveConfig();

private slots:
    void OnConnection();

private:
    void Connect();
    void BeginConnecting();
    void EndConnecting();

    QFutureWatcher<void>* watcher;
    std::unique_ptr<Ui::DirectConnect> ui;
    std::unique_ptr<Multiplayer::RoomForm> room_form;
    Validation validation;
    Core::System& system;
};
