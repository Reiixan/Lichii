// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <utility>

#include <QCoreApplication>
#include <QDesktopServices>
#include <QImage>
#include <QUrl>
#include <QWidget>
#include <QtConcurrentRun>

#include "core/core.h"
#include "lichii/bug_report_dialog.h"
#include "lichii/bug_reporter.h"
#include "lichii/spotlight/big_picture.h"

using BugReports::Update;
using Core::Nx2Debug::BugBundle;

BugReporter::BugReporter(Core::System& system_, QWidget* area_, QWidget* window_)
    : QObject(window_), system{system_}, area{area_}, window{window_},
      server{BugReports::BuiltInServer()}, card{new BugReportCard(area_, window_)} {
    connect(&writer, &QFutureWatcher<Written>::finished, this, &BugReporter::OnWritten);
    connect(&server_check, &QFutureWatcher<BugReports::ServerStatus>::finished, this, [this] {
        server_status = server_check.result();
        if (dialog) {
            dialog->SetSizeLimit(std::min(BugBundle::UPLOAD_SIZE_LIMIT, server_status.max_bytes));
            dialog->SetServerMessage(QString::fromStdString(server_status.message));
        }
    });
    connect(card, &BugReportCard::OpenFolderRequested, this, [] {
        QDesktopServices::openUrl(QUrl::fromLocalFile(
            QString::fromStdU16String(BugBundle::DefaultDirectory().generic_u16string())));
    });
    if (server.empty()) {
        return;
    }
    connect(card, &BugReportCard::CancelRequested, this, &BugReporter::Cancel);
    connect(card, &BugReportCard::RetryRequested, this, [this] {
        card->ShowPreparing();
        queue->Retry(followed);
    });
    queue = std::make_unique<BugReports::Queue>(
        BugReports::Queue::Options{.server = server,
                                   .directory = BugReports::DefaultQueueDirectory()},
        [this](const Update& update) {
            QMetaObject::invokeMethod(
                this, [this, update] { OnUpdate(update); }, Qt::QueuedConnection);
        });
}

BugReporter::~BugReporter() {
    Close();
}

void BugReporter::Open() {
    if (dialog) {
        dialog->raise();
        dialog->activateWindow();
        return;
    }
    if (writing) {
        card->show();
        return;
    }
    const bool can_send = CanSend();
    const bool game = system.IsPoweredOn();
    dialog = new BugReportDialog(
        {.can_send = can_send,
         .game = game,
         .size_limit = std::min(BugBundle::UPLOAD_SIZE_LIMIT, server_status.max_bytes)},
        area, window);
    Report next{.stop = std::make_shared<std::atomic<bool>>(false),
                .cancelled = std::make_shared<std::atomic<bool>>(false)};
    next.bundle = std::make_shared<BugBundle>(
        system, BugBundle::Options{
                    .trigger = "ui", .on_screenshot = [panel = dialog](const std::vector<u8>& png) {
                        const auto image =
                            QImage::fromData(png.data(), static_cast<int>(png.size()));
                        QMetaObject::invokeMethod(
                            QCoreApplication::instance(),
                            [panel, image] {
                                if (panel) {
                                    panel->SetScreenshot(image);
                                }
                            },
                            Qt::QueuedConnection);
                    }});
    next.capture = QtConcurrent::run([bundle = next.bundle, stop = next.stop] {
        try {
            bundle->Capture(*stop);
            return QString{};
        } catch (const std::exception& failure) {
            return QString::fromStdString(failure.what());
        }
    });
    captures.addFuture(next.capture);
    report = std::move(next);
    followed.clear();
    card->hide();
    if (can_send && !server_check.isRunning()) {
        server_check.setFuture(QtConcurrent::run(BugReports::AskServer, server));
    }

    connect(dialog, &BugReportDialog::Submitted, this, &BugReporter::Submit);
    connect(dialog, &QDialog::rejected, this, [this] {
        if (report) {
            report->stop->store(true);
            report.reset();
        }
    });
    connect(dialog, &QDialog::finished, this, [this] {
        window->activateWindow();
        if (area->isVisible()) {
            area->setFocus();
        }
    });
    if (Spotlight::IsBigPictureActive()) {
        dialog->setWindowModality(Qt::WindowModal);
        dialog->ShowWithControllerFocus();
    } else {
        dialog->show();
        dialog->activateWindow();
    }
}

void BugReporter::StopCapture() {
    if (report) {
        report->stop->store(true);
    }
}

void BugReporter::Close() {
    if (dialog) {
        dialog->reject();
    }
    StopCapture();
    writer.waitForFinished();
    if (writing && report && report->cancelled->load() && writer.result().queued) {
        queue->Cancel(writer.result().result.path);
    }
    writing = false;
    captures.waitForFinished();
    card->hide();
    queue.reset();
}

void BugReporter::Submit(const QString& description, bool send) {
    report->description = description.toStdString();
    report->send = send;
    card->ShowPreparing();
    Write(send ? std::min(BugBundle::UPLOAD_SIZE_LIMIT, server_status.max_bytes)
               : BugBundle::DEFAULT_SIZE_LIMIT);
}

void BugReporter::Cancel() {
    // While the ZIP is written, the queue may not have it yet: then OnWritten cancels it there.
    if (writing && report) {
        report->cancelled->store(true);
        card->ShowCancelled();
    }
    queue->Cancel(followed);
}

void BugReporter::Write(u64 size_limit) {
    writing = true;
    writer.setFuture(QtConcurrent::run([this, job = *report, size_limit] {
        Written written;
        QFuture<QString> capture = job.capture;
        written.error = capture.result();
        if (!written.error.isEmpty()) {
            return written;
        }
        try {
            written.result = job.bundle->Write(job.description, size_limit);
            if (job.send && !job.cancelled->load()) {
                // Posted before the queue can post an update of this report.
                QMetaObject::invokeMethod(
                    this,
                    [this, path = written.result.path, bytes = written.result.bytes,
                     cancelled = job.cancelled] {
                        followed = path;
                        if (!cancelled->load()) {
                            card->ShowSending({}, 0, bytes, card->isVisible());
                        }
                    },
                    Qt::QueuedConnection);
                queue->Add(written.result.path, BugReports::Summary(written.result.manifest));
                written.queued = true;
            }
        } catch (const std::exception& failure) {
            written.error = QString::fromStdString(failure.what());
        }
        return written;
    }));
}

void BugReporter::OnWritten() {
    const Written written = writer.result();
    writing = false;
    if (report && report->cancelled->load()) {
        // Without it in the queue, this forgets the larger ZIP the server refused.
        queue->Cancel(written.queued ? written.result.path : followed);
        if (!written.queued) {
            report.reset();
        }
        return;
    }
    if (!written.error.isEmpty()) {
        card->ShowFailed(tr("The report could not be written: %1").arg(written.error), false);
        report.reset();
        return;
    }
    if (!report || report->send) {
        return;
    }
    report.reset();
    const auto& result = written.result;
    QString text = tr("A ZIP of %1 MiB is on this PC. Send it only to the Lichii maintainers.")
                       .arg(static_cast<double>(result.bytes) / (1 << 20), 0, 'f', 1);
    if (!result.frame_error.empty()) {
        text += QLatin1Char('\n') +
                tr("No frame capture: %1.").arg(QString::fromStdString(result.frame_error));
    }
    if (!result.dropped.empty()) {
        text += QLatin1Char('\n') + tr("Some files were left out to keep it small.");
    }
    card->ShowSaved(text);
}

void BugReporter::OnUpdate(const Update& update) {
    const bool ours = update.zip == followed;
    const bool cancelled = ours && report && report->cancelled->load();
    const QString id = QString::fromStdString(update.id);
    switch (update.state) {
    case Update::State::Sending:
        if (ours && !cancelled) {
            card->ShowSending(id, update.sent, update.bytes, false);
        }
        return;
    case Update::State::Waiting:
        if (ours && !cancelled) {
            card->ShowWaiting(id, update.problem == Update::Problem::Offline);
        }
        return;
    case Update::State::Cancelled:
        if (ours) {
            card->ShowCancelled();
            // OnWritten still has to see the cancel.
            if (!writing) {
                report.reset();
            }
        }
        return;
    case Update::State::Sent:
    case Update::State::Failed:
        break;
    }
    // Another report's end must not replace the panel or the card of the one being made. Its ID is
    // in Settings.
    if (!ours && (dialog || writing || card->IsBusy())) {
        return;
    }
    if (update.state == Update::State::Sent) {
        if (ours) {
            report.reset();
        }
        card->ShowSent(id);
        return;
    }
    if (cancelled) {
        // OnWritten or the queue ends it.
        return;
    }
    if (ours && report && update.problem == Update::Problem::TooLarge && update.max_bytes != 0 &&
        !report->shrunk) {
        report->shrunk = true;
        Write(update.max_bytes);
        return;
    }
    followed = update.zip;
    const QString kept = tr("The ZIP is still on this PC.");
    switch (update.problem) {
    case Update::Problem::TooLarge:
        card->ShowFailed(tr("It’s larger than the server takes.") + QLatin1Char(' ') + kept, false);
        break;
    case Update::Problem::Expired:
        card->ShowFailed(tr("It didn’t get through for a week.") + QLatin1Char(' ') + kept, true);
        break;
    case Update::Problem::FileGone:
        card->ShowFailed(tr("Its ZIP was moved, changed or deleted."), false);
        break;
    default:
        card->ShowFailed(tr("The server refused it.") + QLatin1Char(' ') + kept, true);
        break;
    }
}
