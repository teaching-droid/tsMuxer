// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "muxForm.h"

#include <QClipboard>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QLabel>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QSysInfo>
#include <QThread>
#include <QVBoxLayout>

#include "ui_muxForm.h"

// The window used to end tsMuxeR itself once 10,000 lines had come in on its error output ("Too many errors!
// tsMuxeR is terminated."). Warnings arrive there too, and some are printed once per frame, so a long mux that the
// command line finishes was cut off part way and its output file left short. tsMuxeR ends by itself on a real
// error. So the window now only stops drawing: it shows the first MAX_SHOWN_LINES lines, counts the rest, and when
// the mux ends shows how many were left out and the last TAIL_LINES of them, where a final error message would be.
const static int MAX_SHOWN_LINES = 10000;
const static int TAIL_LINES = 20;
const static int SCAN_WARNINGS = 7;  // the exit code of a scan that printed warnings

MuxForm::MuxForm(QWidget* parent) : QDialog(parent, Qt::WindowMaximizeButtonHint), ui(new Ui_muxForm), muxProcess(0)
{
    ui->setupUi(this);
    connect(ui->progressBar, &QProgressBar::valueChanged, this, &MuxForm::onProgressChanged);
    connect(ui->abortBtn, &QPushButton::clicked, this, &MuxForm::onAbort);
    connect(ui->okBtn, &QPushButton::clicked, this, &MuxForm::close);
    connect(ui->reportBtn, &QPushButton::clicked, this, &MuxForm::onSaveReport);
    ui->reportBtn->setVisible(false);
    connect(ui->sampleBtn, &QPushButton::clicked, this, &MuxForm::makeSampleRequested);
    ui->sampleBtn->setVisible(false);
}

void MuxForm::closeEvent(QCloseEvent* event)
{
    onAbort();
    event->accept();
}

void MuxForm::changeEvent(QEvent* event)
{
    if (event->type() == QEvent::LanguageChange)
    {
        ui->retranslateUi(this);
    }
    QDialog::changeEvent(event);
}

void MuxForm::prepare(const QString& label)
{
    muxProcess = 0;
    errCnt = 0;
    m_hiddenLines = 0;
    m_hiddenTail.clear();
    m_scanWarnings = 0;
    setWindowTitle(label);
    ui->muxLabel->setText(label + '.');
    ui->progressBar->setValue(0);
    onProgressChanged();  // the line an Abort left
    ui->stdoutText->clear();
    ui->stderrText->clear();
    ui->abortBtn->setEnabled(true);
    ui->okBtn->setEnabled(false);
    ui->okBtn->setText(QCoreApplication::translate("muxForm", "OK"));
    setReportFile(QString());
    ui->sampleBtn->setVisible(false);
    m_aborted = false;
    m_outputComplete = false;
}

void MuxForm::setReportFile(const QString& fileName)
{
    m_reportFile = fileName;
    ui->reportBtn->setVisible(!fileName.isEmpty());
    ui->reportBtn->setEnabled(false);  // until the job has ended and the report is complete
}

bool showReportPreview(QWidget* parent, const QString& title, const QString& text, const bool withSave)
{
    QDialog preview(parent, Qt::WindowMaximizeButtonHint | Qt::WindowCloseButtonHint);
    preview.setWindowTitle(title);
    auto* layout = new QVBoxLayout(&preview);
    auto* note = new QLabel(MuxForm::tr("File names, disc titles, track names and chapter names are replaced by "
                                        "placeholders. This is the text that is attached."),
                            &preview);
    note->setWordWrap(true);
    layout->addWidget(note);
    auto* view = new QPlainTextEdit(text, &preview);
    view->setReadOnly(true);
    view->setLineWrapMode(QPlainTextEdit::NoWrap);
    view->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    layout->addWidget(view);
    auto* buttons = new QDialogButtonBox(&preview);
    if (withSave)
    {
        QPushButton* save = buttons->addButton(MuxForm::tr("Save..."), QDialogButtonBox::AcceptRole);
        QObject::connect(save, &QPushButton::clicked, &preview, &QDialog::accept);
    }
    QPushButton* copy = buttons->addButton(MuxForm::tr("Copy"), QDialogButtonBox::ActionRole);
    buttons->addButton(QDialogButtonBox::Close);
    QObject::connect(copy, &QPushButton::clicked, &preview, [text]() { QGuiApplication::clipboard()->setText(text); });
    QObject::connect(buttons, &QDialogButtonBox::rejected, &preview, &QDialog::reject);
    layout->addWidget(buttons);
    preview.resize(900, 600);
    return preview.exec() == QDialog::Accepted;
}

// ** A MUX STOPS WHEN THE WINDOW ENDS. ** The window names itself to each run of tsMuxeR it starts, as a batch names
// itself to its jobs (TSMUXER_BATCH_PARENT), and a mux, a demux, an image or a sample then stops as on Ctrl+Break when
// the window ends: it removes its unfinished output, and its target stays as it was, as when the window is closed and
// its question answered with Yes. A window ended hard (a crash, the Task Manager) left a mux running unseen to its end
// on Windows, where it replaced its target; on Linux and macOS the mux died at its next line, as the pipe of its
// output had gone, and left its unfinished output: its lines go nowhere now instead (SIGPIPE ignored) until it has
// stopped. A batch (the queue) is named too: it watches the window and stops its job when the window ends
// (batchRunner.cpp, watchCaller), and names itself to its jobs in its place.
void nameWindowTo(QProcess& process, const bool batch)
{
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert(QStringLiteral("TSMUXER_BATCH_PARENT"), QString::number(QCoreApplication::applicationPid()));
    process.setProcessEnvironment(environment);
#ifdef Q_OS_UNIX
    // set at every start, as a QProcess is used again for the next run
    process.setUnixProcessParameters(QProcess::UnixProcessFlags(QProcess::UnixProcessFlag::IgnoreSigPipe));
#endif
    Q_UNUSED(batch);  // a batch is named as a single run is (see above)
}

// Save report... shows the report first, as it will be attached: what it holds can be read before it leaves the
// computer. The file is saved under a name of its own, not one built from the output's name.
void MuxForm::onSaveReport()
{
    QFile file(m_reportFile);
    if (m_reportFile.isEmpty() || !file.open(QIODevice::ReadOnly))
    {
        QMessageBox::warning(this, tr("Save report"), tr("tsMuxeR wrote no report for this job."));
        return;
    }
    const QString text = QString::fromUtf8(file.readAll());
    file.close();
    if (!showReportPreview(this, tr("Save report"), text, true))
        return;

    const QString target = QFileDialog::getSaveFileName(
        this, tr("Save report"), QDir::home().filePath(QStringLiteral("tsMuxeR_report.txt")), tr("Text files (*.txt)"));
    if (target.isEmpty())
        return;
    if (QFile::exists(target))
        QFile::remove(target);
    if (!QFile::copy(m_reportFile, target))
    {
        QMessageBox::warning(this, tr("Save report"), tr("The report could not be saved as \"%1\".").arg(target));
        return;
    }
    QMessageBox::information(this, tr("Save report"),
                             tr("The report is saved as \"%1\". Attach this file to the problem report.")
                                 .arg(QDir::toNativeSeparators(target)));
}

void MuxForm::onProgressChanged()
{
    ui->progressLabel->setText(QObject::tr("Progress: ") + QString::number(ui->progressBar->value() / 10.0, 'f', 1) +
                               '%');
}

void MuxForm::setProgress(int value) { ui->progressBar->setValue(value); }

void MuxForm::addStdOutLine(const QString& line)
{
    // the summary of a scan gives its lines of warnings; muxFinished says the number
    static const QRegularExpression scanWarnings(QStringLiteral("Scan: (\\d+) lines? of warnings"));
    const QRegularExpressionMatch found = scanWarnings.match(line);
    if (found.hasMatch())
        m_scanWarnings = found.captured(1).toInt();
    ui->stdoutText->append(line);
    QTextCursor c = ui->stdoutText->textCursor();
    c.movePosition(QTextCursor::End);
    ui->stdoutText->setTextCursor(c);
}

void MuxForm::addStdErrLine(const QString& line)
{
    if (errCnt >= MAX_SHOWN_LINES)
    {
        const QStringList lines = line.split('\n');
        m_hiddenLines += lines.size();
        m_hiddenTail += lines;
        if (m_hiddenTail.size() > TAIL_LINES)
            m_hiddenTail.erase(m_hiddenTail.begin(), m_hiddenTail.end() - TAIL_LINES);
        return;
    }
    ui->stderrText->append(line);
    errCnt = ui->stderrText->document()->blockCount();
    if (errCnt >= MAX_SHOWN_LINES)
    {
        ui->stderrText->append("---------------------------------------");
        ui->stderrText->append(QObject::tr("Only the first %1 lines are shown here. tsMuxeR goes on, and the last "
                                           "lines are shown when it ends.")
                                   .arg(MAX_SHOWN_LINES));
    }
    QTextCursor c = ui->stderrText->textCursor();
    c.movePosition(QTextCursor::End);
    ui->stderrText->setTextCursor(c);
}

void MuxForm::muxFinished(int exitCode, const QString&, const bool scanEnded)
{
    if (m_hiddenLines > 0)
    {
        ui->stderrText->append("---------------------------------------");
        ui->stderrText->append(QObject::tr("Lines not shown: %1. The last of them:").arg(m_hiddenLines));
        for (const QString& hidden : m_hiddenTail) ui->stderrText->append(hidden);
        m_hiddenLines = 0;
        m_hiddenTail.clear();
        QTextCursor c = ui->stderrText->textCursor();
        c.movePosition(QTextCursor::End);
        ui->stderrText->setTextCursor(c);
    }
    // not after Abort, unless the job had printed its end line (onAbort)
    if (muxProcess && (ui->abortBtn->isEnabled() || m_outputComplete))
    {
        // A scan that printed warnings ends with 7 (ExitCode::ScanWarnings of tsMuxeR): it did what it was run for,
        // and is no error. The number is that of its summary; at least 1, as the code says there were some.
        if (exitCode == 0)
            setWindowTitle(QObject::tr("tsMuxeR successfully finished"));
        else if (exitCode == SCAN_WARNINGS && scanEnded)
            setWindowTitle(QObject::tr("The scan finished. Lines of warnings: %1").arg(qMax(1, m_scanWarnings)));
        else
            setWindowTitle(QObject::tr("tsMuxeR finished with error code %1").arg(exitCode));
        ui->muxLabel->setText(windowTitle() + '.');
        ui->abortBtn->setEnabled(false);
        ui->okBtn->setEnabled(true);
    }
    ui->reportBtn->setEnabled(!m_reportFile.isEmpty());
    // a job that went wrong: a sample of its source may be what the problem report needs. Not a job the user ended
    // with Abort: it was offered then too, as if the source had made the job fail.
    ui->sampleBtn->setVisible(exitCode != 0 && !(exitCode == SCAN_WARNINGS && scanEnded) && m_sampleOffered &&
                              !m_aborted);
    muxProcess = nullptr;  // the run has ended: Abort and a close of this window have nothing more to end
}

void MuxForm::onAbort()
{
    // only a job that still runs: closing the dialog after the end must not take its output away
    // its own pointer: the job's end (muxFinished) gives the process up while it is waited for here
    QProcess* const process = muxProcess;
    if (process == nullptr || process->state() == QProcess::NotRunning)
        return;
    // ** A JOB WHOSE OUTPUT IS COMPLETE IS LET END. ** After "Mux successful complete", "Demux complete." or
    // "bdmv-to-iso complete -> " the output is in place, and the job only prints its last lines, finishes its report
    // and removes its --inner-only folder: some milliseconds, up to a second and a half when the report lists a large
    // source. Abort or the dialog closed in that moment ended it as unfinished, and the window removed the complete
    // output with it. The job is given up to 3 seconds to end by itself now (the window then shows its end as usual);
    // one that has not ended by then is ended, its output is kept, and its end is shown as the job's own
    // (onProcessFinished). So is a job whose end line comes in only while it is ended.
    if (m_outputComplete && process->waitForFinished(3000))
        return;
    ui->abortBtn->setEnabled(false);
    ui->okBtn->setEnabled(true);
    m_aborted = true;  // before the kill: the job's end (muxFinished) comes while it is waited for
    setWindowTitle(QObject::tr("terminating tsMuxeR..."));
    const qint64 pid = process->processId();
    process->kill();
    process->waitForFinished();
    // ** THE SOUND A STOPPED JOB CONVERTED IS REMOVED. ** tsMuxeR is ended at once and runs no code of its own: the
    // sound it converted (tsMuxeR_convert_<computer>_<process>_<n>, in the folder for temporary files) stayed, up to
    // gigabytes of LPCM for a film. Its ffmpeg ends with it.
    if (pid > 0)
    {
        // the computer as tsMuxeR names it (audioConvert: its letters and digits): a folder shared with a container
        // holds files of other computers, whose process numbers mean nothing here
        QString host;
#ifdef Q_OS_WIN
        const QString computer = qEnvironmentVariable("COMPUTERNAME");
#else
        const QString computer = QSysInfo::machineHostName();
#endif
        for (const QChar c : computer)
            if (c.unicode() < 128 && c.isLetterOrNumber() && host.size() < 32)
                host += c;
        if (host.isEmpty())
            host = QStringLiteral("host");
        const QDir temp(QDir::tempPath());
        // its ffmpeg, ended with it, may hold its file a moment longer: a few tries
        for (int attempt = 0; attempt < 10; ++attempt)
        {
            bool left = false;
            for (const QString& name : temp.entryList({QStringLiteral("tsMuxeR_convert_*")}, QDir::Files))
                if (name.section(QLatin1Char('_'), 2, 2) == host &&
                    name.section(QLatin1Char('_'), 3, 3) == QString::number(pid) && !QFile::remove(temp.filePath(name)))
                    left = true;
            if (!left)
                break;
            QThread::msleep(100);
        }
    }
    if (m_outputComplete)
    {
        m_aborted = false;
        return;  // its end was shown as the job's own while it was waited for (muxFinished)
    }
    setWindowTitle(QObject::tr("tsMuxeR is terminated"));
    muxProcess = nullptr;
    ui->reportBtn->setEnabled(!m_reportFile.isEmpty());  // the lines up to the stop are in it
    emit stopped();
}

// After Abort the dialog still read "Muxing in progress. Progress: 33.0%". It now says that the job was stopped and
// what became of its unfinished output, and the button closes it.
void MuxForm::showStopped(const QString& label, const QString& outputLine)
{
    ui->muxLabel->setText(label);
    ui->progressLabel->setText(outputLine);
    ui->okBtn->setText(QObject::tr("Close"));
}

// ** A JOB THAT COULD NOT START ENDS HERE TOO. ** When tsMuxeR could not be started (missing, or found but not allowed
// to run), only a box said so: this window stayed "in progress" with Abort doing nothing and OK greyed, and it still
// held the process, so closing it later ended the next file being examined. It gives the process up now and shows the
// box's words, and OK closes it. Nothing ran: no progress is shown, and no report is offered.
void MuxForm::startFailed(const QString& text)
{
    muxProcess = nullptr;
    setWindowTitle(text);
    ui->muxLabel->setText(text);
    ui->progressLabel->clear();
    setReportFile(QString());
    ui->abortBtn->setEnabled(false);
    ui->okBtn->setEnabled(true);
}

void MuxForm::setProcess(QProcess* proc) { muxProcess = proc; }
