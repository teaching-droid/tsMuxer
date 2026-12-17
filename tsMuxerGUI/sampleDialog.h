// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef SAMPLE_DIALOG_H_
#define SAMPLE_DIALOG_H_

#include <QDialog>
#include <QProcess>

class QCheckBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QRadioButton;
class QSpinBox;
class QTimeEdit;

// "Make a sample...": a part of a source for a problem report, made by tsMuxeR --make-sample (sampleCutter.h). The
// dialog offers what the command offers for the source: an MP4 file only its start, a video stream on its own no time,
// and a Blu-ray title, given as its playlist, the clip it plays at the part asked for.
class SampleDialog : public QDialog
{
    Q_OBJECT
   public:
    // exePath: tsMuxeR itself; lastReport: the report of the last job, which can go into the zip ("" for none)
    SampleDialog(QWidget* parent, const QString& exePath, const QString& source, const QString& lastReport);
    // The input chosen is a DVD title, which is no source of a sample: the dialog says so, and a .VOB file can be
    // chosen
    void explainDvdTitle();

   private:
    void setSource(const QString& source);
    void onBrowseSource();
    void onBrowseTarget();
    void onShowReport();
    void onMake();
    void onFinished(int exitCode, QProcess::ExitStatus status);
    void onError(QProcess::ProcessError error);
    // the controls while tsMuxeR makes the sample: none can change what it was given
    void setRunning(bool running);
    // Close, Esc or the window's X while tsMuxeR runs: it is stopped, and the zip it began is removed
    void reject() override;
    // the copy of the part a run of that process number left in the folder for temporary files
    static void removeSampleCopy(qint64 pid);
    static QString zipWrittenAt(const QString& zip);

    QString m_exePath;
    QString m_lastReport;
    QString m_sampleReport;  // the report of making the sample, shown when it is made
    QString m_running;       // the zip being made; empty when tsMuxeR does not run
    // m_closing before m_proc: a process still running when the dialog goes is ended by the member's own end, which
    // comes first and signals its end to the dialog's slots, and they look at m_closing
    bool m_closing = false;
    QProcess m_proc;
    QLineEdit* m_source;
    QRadioButton* m_start;
    QRadioButton* m_end;
    QRadioButton* m_at;
    QTimeEdit* m_time;
    QSpinBox* m_size;
    QCheckBox* m_addReport;
    QLineEdit* m_target;
    QLabel* m_state;
    QPushButton* m_showReport;
    QPushButton* m_make;
    QPushButton* m_browseSource;
    QPushButton* m_browseTarget;
};

#endif
