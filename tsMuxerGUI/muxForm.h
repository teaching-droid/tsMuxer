// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef MUX_FORM_H_
#define MUX_FORM_H_

#include <QDialog>
#include <QStringList>
class QProcess;
class Ui_muxForm;

// A report as it is attached to a problem report, read-only, with Copy and Close, and Save... when withSave. True when
// Save... was chosen.
bool showReportPreview(QWidget* parent, const QString& title, const QString& text, bool withSave);

// Called before a run of tsMuxeR is started: the run is named the window's, so that a job stops when the window ends
// (muxForm.cpp). batch: the run is the queue (--batch).
void nameWindowTo(QProcess& process, bool batch);

class MuxForm : public QDialog  // QWidget
{
    Q_OBJECT
   public:
    explicit MuxForm(QWidget* parent);
    void prepare(const QString& label);
    void setProgress(int value);
    void addStdOutLine(const QString& line);
    void addStdErrLine(const QString& line);
    // scanEnded: the run was a scan and ended by itself, so exit code 7 is its "warnings were printed"
    void muxFinished(int exitCode, const QString& prefix, bool scanEnded = false);
    void setProcess(QProcess* proc);
    void showStopped(const QString& label, const QString& outputLine);
    void startFailed(const QString& text);  // the job could not be started: says so, and OK closes the window
    void abort() { onAbort(); }             // as the Abort button
    // The report tsMuxeR writes for this job (--report), or none: Save report... keeps a copy when the job has ended
    void setReportFile(const QString& fileName);
    [[nodiscard]] QString reportFile() const { return m_reportFile; }
    // "Make a sample..." offered when the job ends with an error; not for a job whose source is no file to sample
    void setSampleOffered(const bool offered) { m_sampleOffered = offered; }
    // The job printed the line that ends its work ("Mux successful complete", "Demux complete.", "bdmv-to-iso
    // complete -> "): its output is in place. Abort and the dialog's close then let it end first (onAbort).
    void setOutputComplete(const bool complete) { m_outputComplete = complete; }
    [[nodiscard]] bool outputComplete() const { return m_outputComplete; }
    // The job is being ended by Abort or the dialog's close (onAbort)
    [[nodiscard]] bool aborted() const { return m_aborted; }

   signals:
    // tsMuxeR was stopped with Abort, or with the dialog closed, and has ended
    void stopped();
    // "Make a sample...", offered when a job ends with an error
    void makeSampleRequested();

   protected:
    void closeEvent(QCloseEvent* event) override;
    void changeEvent(QEvent* event) override;
   private slots:
    void onProgressChanged();
    void onAbort();
    void onSaveReport();

   private:
    int errCnt;
    int m_hiddenLines = 0;     // error-output lines that came in after the shown ones
    int m_scanWarnings = 0;    // what the summary of a scan gives as its lines of warnings
    QStringList m_hiddenTail;  // the last of those, shown when the mux ends
    Ui_muxForm* ui;
    QProcess* muxProcess;
    QString m_reportFile;
    bool m_sampleOffered = true;
    bool m_aborted = false;         // the job was ended with Abort (onAbort), not by itself
    bool m_outputComplete = false;  // the job printed its end line (setOutputComplete)
};

#endif
