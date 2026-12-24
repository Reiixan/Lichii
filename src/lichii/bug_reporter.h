// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

#include <QFutureSynchronizer>
#include <QFutureWatcher>
#include <QObject>
#include <QPointer>
#include <QString>

#include "core/debugger/nx2_bug_bundle.h"
#include "frontend_common/bug_report_upload.h"

class BugReportCard;
class BugReportDialog;
class QWidget;

namespace Core {
class System;
}

/// Help → Report a Bug and its hotkey: captures the moment the player asked, shows the panel,
/// writes the ZIP (docs/nx2/bug-bundle.md) and sends it, or saves it in a build without a report
/// server.
class BugReporter final : public QObject {
    Q_OBJECT

public:
    /// The panel and the card sit in the corner of `area`, the game, or of the window without one.
    BugReporter(Core::System& system, QWidget* area, QWidget* window);
    ~BugReporter() override;

    /// False in a build without a report server, which only saves the ZIP.
    bool CanSend() const {
        return !server.empty();
    }
    void Open();
    /// The game is about to stop: the report goes on with what it has.
    void StopCapture();
    /// Lichii is closing. Waits for a report being written, which is sent at the next start.
    void Close();

private:
    struct Report {
        std::shared_ptr<std::atomic<bool>> stop;
        /// The player cancelled it on the card
        std::shared_ptr<std::atomic<bool>> cancelled;
        std::shared_ptr<Core::Nx2Debug::BugBundle> bundle;
        /// The capture's error, empty when it ran.
        QFuture<QString> capture;
        std::string description;
        bool send{};
        bool shrunk{};
    };
    struct Written {
        bool queued{};
        Core::Nx2Debug::BugBundle::Result result;
        QString error;
    };

    void Submit(const QString& description, bool send);
    void Write(u64 size_limit);
    void OnWritten();
    void Cancel();
    void OnUpdate(const BugReports::Update& update);

    Core::System& system;
    QWidget* area;
    QWidget* window;
    const std::string server;
    BugReports::ServerStatus server_status;
    QFutureWatcher<BugReports::ServerStatus> server_check;
    QPointer<BugReportDialog> dialog;
    BugReportCard* card;
    /// The report in the panel or on the card
    std::optional<Report> report;
    std::filesystem::path followed;
    QFutureSynchronizer<QString> captures;
    QFutureWatcher<Written> writer;
    /// From Write to OnWritten, which runs a little after the writer has finished
    bool writing{};
    std::unique_ptr<BugReports::Queue> queue;
};
