#ifndef IMPORTDEDUPE_H
#define IMPORTDEDUPE_H

#include "deduppch.h"

#include <QObject>
#include <QString>
#include <QVector>
#include <QSet>
#include <QHash>
#include <memory>
#include <mutex>
#include <atomic>

class ImageDeduplicateWindow;

/*
 * ============================================================================
 * Import deduplication/gallery organizer session
 * ============================================================================
 *
 * Scenario: When E-H (B) lacks files, fill them from Pawchive (A). The directory structures on both sides are different.
 * After the session merged "Clean up the files in B that are duplicated with A and fill in the missing files in A" into one plan
 * Operations to be performed to avoid deleting and then creating duplicate disks:
 *
 * Stage 1 (binary) recursively scans [all] files of A and B (pictures/PSD/ videos/others are counted),
 * Press Size -> SHA-256 -> Verify byte by byte to find files with exactly the same content.
 * Then follow the "same hash group" rule to decide which entity in each group should be left in B
 * Relative path (the relative path of A is the basis of the target structure).
 *
 * Phase 2 (manual) The [image] that does not match the binary is handed over to the existing ImageDeduplicateWindow
 * (Delayed Execution Mode) Do a visual comparison and let the user decide which side to keep. in the window
 * The disk cannot be changed - otherwise previous/jump these navigation actions will cause disk writing.
 *
 * Phase 3 (Finishing) A unique -> stay in A; B unique -> move to not_in_a/ in the directory where it is located;
 * The plan internally allocates non-conflicting target names, and adds the _num suffix to conflicting ones.
 *
 * All real file operations are postponed until [after the window is closed] and are uniformly executed by executePlan():
 * Do a security check first (whether the source is still there, whether the content has changed, whether there is any conflict in the target, and whether there are any conflicting operations),
 * Then press the Recycle Bin -> Move sequence to execute. The failed single record will be skipped and other files will not be involved.
 *
 * Log: LogWidget sent to MainWindow through logMessage signal (the first error pops up automatically),
 * At the same time, write the plan and the execution results of each operation into a JSONL operation log (which can be checked afterwards).
 */
namespace importdedupe {

/* Log level (the value is aligned with MainWindow::appendDownloadLog / ktb::LogLevel) */
enum class Level : int {
    Info    = 0,
    Detail  = 1,
    Good    = 2,
    Warning = 3,
    Error   = 4
};

/* A file operation in the plan */
struct FileOp {
    enum class Kind {
        Trash,   // Move to system recycle bin (never permanently deleted)
        Move     // Move (across disks if necessary: copy + verify + delete source)
    };

    Kind    kind = Kind::Trash;
    QString source;
    QString target;      // Move dedicated
    QString reason;      // Human explanation (written into logs and plan files)
    QString origin;      // Source tag: "binary:<hash16>" / "pair:<path in A>"
    int     decisionSeq = 0;   // For conflict resolution (see PairInfo::decisionSeq)

    /* A snapshot of the source file during planning. Use it to check "whether the file has been modified externally" before execution. */
    qint64     sourceSize    = -1;
    qint64     sourceMtimeMs = -1;
    QByteArray sourceHash;     // May be empty (files that have not been hashed)
};

/*
 * A scanned file (relative path + content fingerprint).
 * Putting it in the namespace (rather than a private nested type of the session class) is to make the free functions in .cpp
 * ——Scan / Hash / Group / Verify —— You can use it directly as a parameter without having to put the implementation into the class.
 */
struct ScannedFile {
    bool       fromA = true;
    QString    rel;        // For paths relative to their respective roots, use '/'
    QString    abs;
    qint64     size = 0;
    qint64     mtimeMs = 0;
    QByteArray hash;       // 32 bytes SHA-256; files not participating in hashing are empty
};

/* Results of Phase 1 (Binary Scan): The scanning thread writes once and then reads only */
struct ScanResult {
    QString rootA, rootB;
    QVector<ScannedFile> files;      // All of A come first, and all of B come last, in natural order.
    QVector<QVector<int>> groups;    // Same hash group; element order = files subscript order

    int skippedSymlinks   = 0;
    int skippedCacheFiles = 0;
    int skippedQuarantine = 0;       // Files in the duplicate / .recycle_bin* directory
    int hashFailures      = 0;
    int collisionSplits   = 0;       // "Hash collision" group separated by byte-by-byte verification
};

/* The user’s final decision in the window (UI thread snapshot to the execution thread) */
struct PairDecision {
    QString pathA, pathB;
    int state = 0;
    int seq = 0;
    /*
     * Which sides of this pair have been deleted (bit mask, see pairstate_math.h).
     * The "only delete one side" on the failed pair is a composite state: state remains in Invalid*, and the deletion is only recorded here;
     * The plan generator must use ownRemovalBits to judge together, otherwise this deletion will be silently discarded.
     */
    int removedMask = 0;
};

/* The execution results of each operation in the execution phase (written into the JSONL operation log) */
struct OpOutcome {
    int     index = -1;
    QString status;      // ok / skipped / failed
    QString detail;
    QString finalTarget;
};

/*
 * The disposition status of a single file in the plan.
 * It is the carrier for transmitting results between "Phase 1 → Phase 2 → Phase 3":
 * Only files with Unhandled will fall into the "unmatched" rule (and visual comparison candidates).
 */
enum class Disp {
    Unhandled,        // No resolution yet
    Trash,            // Plan to send to system recycle bin
    MoveToTarget,     // Plan to move to target (either move into the target path of B or not_in_a)
    InPlaceAtTarget,  // The content is already at the target location, no need to move
    KeepInA           // Reserved at A (no operation generated)
};

class ImportDedupeSession : public QObject
{
    Q_OBJECT

public:
    /* Session stage (Idle = no ongoing session) */
    enum class Phase { Idle, Scanning, AwaitingUser, Executing };

    explicit ImportDedupeSession(QObject *parent = nullptr);
    ~ImportDedupeSession() override;

    /*
     * Start an import arrangement. rootA = structural datum (Pawchive), rootB = source and target (E-H).
     * window is created by main() and held by MainWindow. It is only borrowed here (without taking over the life cycle).
     * The legality of the path is first verified by the caller (MainWindow).
     */
    void start(const QString &rootA, const QString &rootB, ImageDeduplicateWindow *window);

    /* The session has not ended yet (scanning / waiting for the user to make a decision in the window / executing the plan) */
    bool isActive() const { return m_phase != Phase::Idle; }
    /*
     * Is the background thread still alive (scanning/executing).
     *
     * Previously isActive() only looked at m_phase: when the thread exited early due to cancellation/exception and no one changed phase,
     * This session will always be "alive" - the interface shows "the last import and sorting has not ended yet",
     * But there is no task in the deduplication window, so the program can only be restarted.
     */
    bool hasLiveWorker() const {
        return m_scanRunning.load(std::memory_order_relaxed)
            || m_execRunning.load(std::memory_order_relaxed);
    }
    /*
     * Session state self-test. Returning true means that a "no corresponding background thread/no corresponding window" was found.
     * 's dead session, and has reset it to Idle (the caller can safely reset to start).
     *
     * Trigger conditions (all requirements are "there is really no one working for it"):
     * Scanning but no scanning thread
     * Executing but there is no execution thread
     * AwaitingUser, the window is no longer in any session (this import is neither running nor queued)
     */
    bool recoverStaleSession();
    /* Doing time-consuming background work (scanning or executing) */
    bool isBusy() const {
        const Phase p = m_phase;
        return p == Phase::Scanning || p == Phase::Executing;
    }
    /*
     * The behavior of closing the window and asking:
     * Ask real pop-up box asks "Execute sorting/Continue comparison/Abandon this sorting";
     * Execute Don’t ask, execute directly (unattended/test);
     * Abort Don't ask, just give up (test the "give up" path).
     */
    enum class ClosePrompt { Ask, Execute, Abort };
    void setClosePrompt(ClosePrompt p) { m_closePrompt.store(static_cast<int>(p)); }
    /* Test/unattended use: Turn off the confirmation box of "There are still unprocessed image pairs" and execute directly according to the current results. */
    void setInteractiveCloseConfirm(bool on) {
        setClosePrompt(on ? ClosePrompt::Ask : ClosePrompt::Execute);
    }

    /* Statistics of the latest plan (for reporting/testing) */
    int     lastPlannedMoves() const   { return m_lastMoves.load(std::memory_order_relaxed); }
    int     lastPlannedTrashes() const { return m_lastTrashes.load(std::memory_order_relaxed); }
    QString lastPlanLogPath() const    { return m_lastPlanLogPath; }
    /* Execution results: Number of successful/skipped/failed items */
    int lastExecutedOk() const      { return m_lastOk.load(std::memory_order_relaxed); }
    int lastExecutedSkipped() const { return m_lastSkipped.load(std::memory_order_relaxed); }
    int lastExecutedFailed() const  { return m_lastFailed.load(std::memory_order_relaxed); }

    /*
     * "Natural sort key" in pure functional form (same semantics as natural_key of dedupe_move_to_trash.py:
     * a2 < a10). It is used in both the scanning order and the order of elements in the same hash group to ensure that the results are reproducible.
     * Exposed so that tests can independently check the ordering rules.
     */
    static QString naturalKey(const QString &text);
    /* The target path of the unique file B: not_in_a/ in the directory where it is located; it is already in not_in_a and remains in place. */
    /*
     * Destination of "B unique" files: <B root>/not_in_a/<path relative to B root>.
     * When already under not_in_a, return to the original path (no longer nested).
     */
    static QString notInATargetPath(const QString &bFilePath, const QString &rootB);

signals:
    /* One line of log (level see importdedupe::Level) */
    void logMessage(const QString &line, int level);
    /* The session is completely ended: ok means there are no errors, and the number of failed is 0 */
    void sessionFinished(bool ok, const QString &summary);
    /*
     * The user chose "abandon this cleanup" in the window closing query: none of the plans were executed and the disk was not modified.
     * Separate from sessionFinished (false) - giving up voluntarily is not an "error", and a red error message should not pop up.
     */
    void sessionAborted(const QString &summary);

private:
    /* ---- A session context passed between UI thread/background thread ---- */
    struct SessionData {
        QString rootA, rootB, rootALower, rootBLower;
        std::shared_ptr<const ScanResult> scan;
        /* Phase 1 (binary) generation operations and per-file disposition */
        QVector<FileOp> binaryOps;
        QVector<Disp>   disp;
        /* Visual comparison candidates (absolute paths); files scheduled in stage one are not included */
        QStringList candidateA, candidateB;
        QSet<QString> excludedLower;    // Normalized path (lowercase)
        /* User judgment (UI thread snapshot when the window is closed) */
        QVector<PairDecision> decisions;
    };

    void log(const QString &line, Level level = Level::Info);
    /*
     * A copy of the session log is placed at the same time.
     *
     * Session logs are also written to text logs
     * (<logDir>/import_dedupe/import_YYYYMMDD_HHmmss.log), and forwarded to the log window;
     * The disk is placed before scanning starts, and each step is timestamped, so you can locate it directly if it gets stuck.
     */
    void openSessionLog();
    void writeSessionLog(const QString &line);

    /* ============ Phase 1: Binary Scan (Background Thread) ============ */
    void startScan();
    void scanThreadMain(std::shared_ptr<SessionData> data);
    /*
     * When the scanning thread exits early due to cancellation, return to the UI thread to close the "scanning" status.
     * Otherwise, phase will still stop at Scanning after the thread exits, and the session will become an inoperable residual state.
     * (See comments for recoverStaleSession).
     */
    void abortScanOnUi();
    void hopToUi(const std::function<void()> &fn);
    void onScanFinished(std::shared_ptr<SessionData> data);

    /* ============ Phase 2: Hand over the candidate images to ImageDeduplicateWindow ============ */
    void openWindowForUser(std::shared_ptr<SessionData> data);
    /*
     * The ending after the window closes.
     * takeDecisionsFromWindow=false path for "no pictures requiring manual comparison":
     * What remains in the window at this time is the result of the [last session] and cannot be used as this judgment.
     */
    void onWindowClosed(bool takeDecisionsFromWindow);
    /*
     * The user selected "abandon" in the window-closing query: discard the plan, execute nothing, and leave the disk as is.
     * Note that the "duplicate files" in the binary stage are only plans recorded in memory (Trash/Move operation list),
     * The real recycle bin/move never happens only in executeOps() - so giving up means "not executing".
     */
    void abortSession();
    void executeOnly();      // No candidate image: skip the window and execute the plan directly

    /* ============ Phase 3: Generate and execute plan (background thread) ============ */
    void startExecution(std::shared_ptr<SessionData> data);
    void execThreadMain(std::shared_ptr<SessionData> data);
    void finishSession(bool ok, const QString &summary);

    Phase m_phase = Phase::Idle;

    /*
     * Background thread survival mark (thread entry is set, exit is reset, RAII ensures that exceptions can also be reset).
     * Cooperate with m_phase to determine "whether the session is dead", see recoverStaleSession().
     */
    std::atomic<bool> m_scanRunning{false};
    std::atomic<bool> m_execRunning{false};
    /*
     * The scanning thread has delivered the result to UI(hopToUi(onScanFinished)).
     *
     * The thread exits to UI. There is a short period between actually processing this queued message. "No one runs, phase or
     * Scanning" gap; if there is no such mark, during that period, clicking on the import and sorting will
     * The scan results of a few minutes are discarded as dead sessions.
     */
    std::atomic<bool> m_scanResultPending{false};

    /* Session text log (see openSessionLog) */
    QString    m_sessionLogPath;
    std::mutex m_sessionLogMutex;

    QString m_rootA, m_rootB;
    ImageDeduplicateWindow *m_window = nullptr;
    /*
     * sessionSerial of the window when handing the picture to the window (see ImageDeduplicateWindow::sessionSerial).
     * The window closing callback first compares: the number has changed, indicating that the window has been used by another session (clear file / remove cover /
     * Ordinary deduplication) has changed the data, importPairResults() is not the judgment of this import and sorting, and must be abandoned.
     */
    quint64 m_windowSessionSerial = 0;

    std::shared_ptr<SessionData> m_data;   // Only used in UI thread

    std::atomic<bool> m_cancel{false};
    /* For the method of closing the window and asking, see ClosePrompt */
    std::atomic<int>  m_closePrompt{static_cast<int>(ClosePrompt::Ask)};

    std::atomic<int>  m_lastMoves{0};
    std::atomic<int>  m_lastTrashes{0};
    std::atomic<int>  m_lastOk{0};
    std::atomic<int>  m_lastSkipped{0};
    std::atomic<int>  m_lastFailed{0};
    QString           m_lastPlanLogPath;

    std::thread m_scanThread;
    std::thread m_execThread;

    void joinThreads();
};

} // namespace importdedupe

#endif // IMPORTDEDUPE_H
