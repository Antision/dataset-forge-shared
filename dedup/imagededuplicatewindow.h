#ifndef IMAGEDEDUPLICATEWINDOW_H
#define IMAGEDEDUPLICATEWINDOW_H

#include "deduppch.h"
#include "ui_imagededuplicatewindow.h"
#include "DedupImageDisplayWidget.h"
#include "dedupworker.h"
#include "lrucache.h"
#include "dedupenv.h"
#include "duplicatepairlistview.h"
#include "foldercompare.h"
#include "foldergroup.h"
#include "litewindow.h"         // Window frame: full-width title bar + three buttons + four-sided zoom

#include <deque>
#include <QSet>
#include <QQueue>
#include <functional>

class FolderCompareWidget;

/*
 * PairState / isInvalidPairState is defined in pairstate_math.h (pure header file, single testable).
 * The bit operation rules of "superposition state" are also defined there, and the filtering function relies on it.
 */
#include "pairstate_math.h"

struct PairInfo {
    int idxA = -1;
    int idxB = -1;
    int pHashDistance = INT_MAX;
    int dHashDistance = INT_MAX;
    /*
     * ORB geometric consistency rate = RANSAC interior point / Lowe hit (0..1).
     * It is both the criterion (m_orbMinInlierRatio) and "ORB similarity" displayed on the interface,
     * So when users see 0.89, they know why this pair was deemed a duplicate.
     */
    double orbMatchRatio = 0.0;
    /* RANSAC Internal points, the other half of the criterion; used for logs/prompts, not involved in displaying percentages */
    int orbInliers = 0;

    bool pixelRatioComputed = false; // NEW: pixel diff ratio has been computed
    double pixelDiffRatio = 1.0; // 0..1 (computed ratio)
    /*
     * pixel diff Number of consecutive failures.
     * When failure occurs (matrix cannot be retrieved/allocation fails), do not lock the result first and give several retry opportunities.
     * To avoid an accidental failure, mark this pair permanently as "pix diff = 1".
     */
    int pixelDiffFailures = 0;

    /*
     * Aligned display (prefetch window cache).
     * It is only valid for pair "within the prefetch window" (the nearest Pending pair forward, the nearest non-Invalid pair backward),
     * Once the window slides out, it will be released immediately, so all the full-resolution images of pair will not be stored in the memory.
     * When switching pair, directly take these two, and there is no need to decode or realign the hit.
     */
    QImage displayPairA;
    QImage displayPairB;
    bool displayPairReady = false;

    PairState state = PairState::Pending;
    /*
     * true = This pair is automatically processed by the program and is not clicked by the user on the interface.
     * Attribution statistics must exclude it to avoid counting the program's own actions into the "bias caused by human decision-making."
     * The batch with identical pixels is still processed as "User presses auto remove". Currently, there is no code to set it to true;
     * It is retained because the statistical caliber requires distinguishing between these two sources.
     */
    bool autoResolved = false;
    /*
     * Superposition state: Which side of this pair has been removed (bit 1=A, bit 2=B).
     *
     * It will be used only when state is Invalid*, for example, "due to failure of other pairs (invalid d),"
     * Another one was deleted in this screening (removed e)". Both the reason for the failure and the fact of deletion are retained and displayed as
     * "InvalidA + RemovedB"; valid pairs do not need to be superimposed, RemovedA/RemovedB/RemovedBoth
     * Already able to express "which side was deleted".
     */
    quint8 removedMask = 0;

    /*
     * The second superposition axis: which side has been removed by [other pair] (bit 1=A, bit 2=B).
     *
     * The difference between removedMask: removedMask records "who was deleted in this pair", which is only meaningful when Invalid*;
     * invalidMask is meaningful for all states - the controls for Skipped / Removed* may be
     * Other pairs become invalid after deleting one of them, and PairState cannot be expressed.
     * When you see it, you must treat it as "invalid" (restore / batch / menu all go to pairLooksInvalid).
     */
    quint8 invalidMask = 0;

    mutable std::mutex stateMutex;   // New: Protect mutable state above

    /*
     * Record "Who changed A/B into Invalid":
     * When you click on the Invalid item, you can jump directly to that pair. 0 means no record.
     */
    int invalidCauseForA = 0;   // pairIndex+1
    int invalidCauseForB = 0;

    /*
     * The sequence number of the last action of this pair (incrementally allocated by ImageDeduplicateWindow::m_decisionSeq).
     *
     * Why you need it: Import sorting postpones file operations to be executed uniformly after the window is closed, so it may occur
     * "The same file is judged as two conflicting things by two different pair" situations, such as
     * pair1(A1,B1) -> RemoveB: Keep A1 and plan to move it into B
     * pair2(A1,B2) -> RemoveBoth: Send A1 to the recycle bin as well
     * Both cannot be executed at the same time. With the serial number, the decision can be made based on the "user's last intention" instead of just picking one at random.
     */
    int decisionSeq = 0;
};

/* Translate PairState into a readable string (for list display) */
const char *pairStateName(PairState state);
/* The integer value of PairState (only int is stored in the list) */
inline int pairStateToInt(PairState s) { return static_cast<int>(s); }

struct ActionRecord {
    enum Type { None, RemoveA, RemoveB, RemoveBoth, Skip } type = None;
    QString movedA_from;
    QString movedA_to;
    QString movedB_from;
    QString movedB_to;
};

class ImageDeduplicateWindow : public LiteWindow {
    Q_OBJECT
public:
    explicit ImageDeduplicateWindow(QWidget* parent = nullptr);
    ~ImageDeduplicateWindow() override;

    /* ============ File operation mode (key switch for importing, sorting and reusing this window) ============ */
    /*
     * Immediate: default behavior. remove/restore immediately change FileEntry and change the physical rename
     * Leave it to m_fileOpPool for serial execution (exactly the same as before adding this switch).
     * Deferred: For import and sorting. remove/restore only updates the comparison status and the semantics of "pending execution plan",
     * Never touch the disk or change it currentPath - the file must stay where it is,
     * Otherwise, the window itself will not be able to continue reading and comparing images (it is "remove it first and then find a way to restore it"
     * the reverse side). The real move/recycle bin is performed by the unified schedule after the session ends.
     */
    enum class FileOpMode { Immediate, Deferred };

    void setFileOpMode(FileOpMode mode) { m_fileOpMode = mode; }
    FileOpMode fileOpMode() const { return m_fileOpMode; }

    /*
     * Session code: Each time load* (common deduplication/import sorting/remove cover/clear file) will be +1.
     *
     * The window is a long-lived object in main(), shared by four types of sessions. External session noted after load
     * This number is closeEvent. When receiving importSessionClosed, compare it first: the number change description window
     * The data has been exchanged by another session, and the importPairResults() in this signal is not your own.
     * Judgment, must be ignored. Without this layer of verification, remove cover / clear file / import dedupe
     * By sharing a signal, it is possible to regard the judgments of other sessions as one's own plan to execute.
     */
    quint64 sessionSerial() const { return m_sessionSerial; }

    /*
     * ===== Task queue (four types of sessions share this window) =====
     *
     * The caller is no longer directly load*, but enqueueSession:
     * · Window is idle -> execute immediately;
     * · Window busy -> Queued, current task ends (closeEvent, including "Next Task" button)
     * Then automatically start the leader.
     * start is a self-contained lambda (load* + show/raise). The window is only responsible for scheduling.
     */
    void enqueueSession(const QString &label, std::function<void()> start);
    /* Whether there is currently a task in the window (after load ~ before closeEvent) */
    bool sessionActive() const { return m_sessionActive; }

    /*
     * Show the window and bring it to the front reliably.
     *
     * A bare show() is a no-op when Qt still believes the window is visible
     * (WA_WState_Visible set) while the native window has been hidden - e.g.
     * after closing the window from the taskbar. Use this for every "summon the
     * window" path (the deduplicate button menu, queued sessions, etc.).
     */
    void showAndRaise();

    /*
     * At the end of the import sorting session, the "final judgment for each pair of images" is exported.
     * It only makes sense in Deferred mode: the files are still in place, and pathA/pathB is the path during scanning.
     * state is the integer value of PairState; decisionSeq see PairInfo::decisionSeq.
     */
    struct ImportPairResult {
        QString pathA;
        QString pathB;
        int     state = 0;
        int     decisionSeq = 0;
        /*
         * Which sides of this pair have been deleted (bit mask, see SideBitA/SideBitB of pairstate_math.h).
         *
         * Must be exported: "Delete only one side" on the failed pair produces a composite state (such as InvalidB + deleted A),
         * state Only InvalidB is left. The plan generator will delete this and silently discard it when deriving according to state.
         * Consumers use ownRemovalBits (state, removedMask) to get "This pair has been truly deleted"
         * Which sides", don't just switch (state).
         */
        int     removedMask = 0;
    };
    QVector<ImportPairResult> importPairResults();

    /* Whether the scanning + matching of candidate images has been completed (use this to determine whether there are results when closing the window for import and sorting) */
    bool importScanDone() const { return m_importScanDone.load(std::memory_order_relaxed); }

    /*
     * Import the query hook before closing the window in sorting mode, and return one of three results:
     * Execute is allowed to be closed, and the session is executed according to the current judgment (including the binary stage).
     * KeepOpen Cancel this closure and continue comparing in the window
     * AbortSession Close the window and give up the entire import arrangement - none of the plans are executed
     */
    enum class ImportCloseResult { Execute, KeepOpen, AbortSession };

    /*
     * Inject shutdown query hook. ImportDedupeSession Use it to pop up "Execute sorting/Continue comparison/Abandon this sorting".
     * When returning AbortSession, the window will send importSessionAborted(), which is planned by the session discard.
     */
    void setImportCloseHandler(std::function<ImportCloseResult()> handler)
    {
        m_importCloseHandler = std::move(handler);
    }

    // load folders (can be called multiple times). Will reset state.

    void load(const auto &folders)
    {
        beginLoad(folders, /*importMode=*/false);
    }

    /*
     * Import and organize dedicated loading: The only difference from load() is to enter Deferred mode and mark the session start,
     * In this way, the session will be notified to execute the plan when the window is closed.
     */
    void loadImportSession(const auto &folders)
    {
        beginLoad(folders, /*importMode=*/true);
    }

    /*
     * remove cover / tag merge Special: Show only the given (A=content, B=cover) pairs.
     *
     * Do not walk the pHash/dHash threshold of buildPairsFromFiles - these pairs are caller-by-directory structures
     * Picked out, pHash must be visible to the user even if the distance is large (for example, the cover is a crop + mask of the content).
     * Like loadImportSession, Deferred: does not touch the disk before closing the window.
     */
    void loadPairSession(const QVector<QPair<QString, QString>> &pairs);
    /*
     * Explicit "with initialization" version of the session (used by tag merge).
     *
     * The selections that have been made in the preview window must be passed in together, otherwise opening the deduplication window will delete them all.
     * Reset to Pending. When repeatedly calling the same batch of pair (the path set is completely consistent), no rescan will be performed.
     * Do not recalculate pix diff, just apply states back to the existing m_pairs, and continue the session.
     */
    struct PairInitialState {
        QString pathA;
        QString pathB;
        int state = 0;          // PairState
        int removedMask = 0;
    };
    void loadPairSessionWithStates(const QVector<QPair<QString, QString>> &pairs,
                                   const QVector<PairInitialState> &states);
    /// Applies states to the current explicit session without scanning.
    void applyPairStates(const QVector<PairInitialState> &states);
    /// True when the given explicit pairs are exactly the loaded batch.
    bool hasPairBatch(const QVector<QPair<QString, QString>> &pairs);
    /// True when `pairs` contains every loaded pair plus new ones (no removal).
    bool isPairSuperset(const QVector<QPair<QString, QString>> &pairs);

    /*
     * ===== clear file Special: A = Compressed package decompression content, B = Scattered image =====
     *
     * The difference between load()/loadImportSession():
     * · Only the pair A↔B is created (no comparison will be made within the same group): between multiple root directories decompressed from multiple compressed packages
     * Nor should they be compared with each other, so use compareSide instead of rootInputFolder for isolation;
     * · A side is forced to the left (the left side that the user sees is always the one in the compressed package);
     * · Sort first by grouping the decompression root directory on the A side, within the group pHash -> pix -> ORB -> dHash;
     * · Deferred: closes the window = submit, and the sessions of clear and file are uniformly deleted to the recycle bin;
     * · Do not do the "automatic removal of complete duplicates / deduplication of resource files" in the main process of the folder (those two will directly change the disk).
     *
     * Each item in folders is an input directory for a scan:
     * A group = decompression root (can be multiple), B group = directory where the compressed package is located + fileFilter (only direct files are included).
     */
    struct ZipCompareFolder {
        QString folder;
        QString regexFilter;
        int     internal = 0;        // InternalDedup::None
        bool    cache = false;
        bool    reuseCache = false;
        int     compareSide = 0;     // 0 = A (compressed package content), 1 = B (scattered image)
        /*
         * The B side must be in the same directory tree as the false: scatter image and the zip decompressed image.
         * (attachments/ and attachments/<zip name>/), recursive collection unpacks that content
         * Compare them again as scatter diagrams, and write their records into tscch of attachments.
         */
        bool    recursive = true;
        std::function<bool(const QString &)> fileFilter;
    };
    void loadZipCompareSession(const QVector<ZipCompareFolder> &folders);

    // runtime control for pixel-diff behavior
    void setEnablePixelDiff(bool enable);   // Control whether to calculate pixel diff (ratio)

    /*
     * m_mutex RAII flag for reentrancy protection (see details in .cpp).
     * The internal function will skip repeated locking when "the caller already holds m_mutex".
     * Avoid recursive locking by the same thread - this will cause a direct deadlock on Windows and SRWLock.
     * Use "depth" instead of bool to ensure that multi-level nesting is correct.
     */
    class MMutexScope {
    public:
        explicit MMutexScope(int &depth);
        ~MMutexScope();
    private:
        int &m_depth;
    };

signals:
    /* The log in the window is synchronized to LogWidget in the main window (level: 0=Info, 3=Warning) */
    void logMessage(const QString &line, int level);
    /* The window is really closed (not hidden): the main window accordingly closes the log window of the half-selected path. */
    void windowClosed();
    /* The window for importing and organizing the session is closed (the file operation has not yet been executed at this time, and the session is responsible for unified execution) */
    void importSessionClosed();
    /*
     * The user selected "Abandon" in "Whether to perform sorting": the window has been closed and the session must be discarded.
     * Separate from importSessionClosed, otherwise the session cannot distinguish between "execute" and "abandon".
     */
    void importSessionAborted();
    /*
     * Import finishing/clear file This type of external session "really started" (beginLoad has +1 session generation).
     *
     * The window actively broadcasts it in beginLoad, so the session side will not miss it. If the session is only in
     * sessionSerial() is read in lambda of enqueueSession. Once lambda is blocked due to window busy
     * Queued or closed on the way load without execution, the closing callback will park the session forever in "Waiting for User"
     * Status (after the window is closed, the import and finishing can no longer be clicked).
     */
    void importSessionStarted(quint64 serial);

protected:
    // override to capture space press for drag enable
    void keyPressEvent(QKeyEvent *ev) override;
    // void keyReleaseEvent(QKeyEvent *ev) override;
    bool eventFilter(QObject *obj, QEvent *event) override;
    /*
     * In import sorting mode, closing the window is the trigger point of "Execution Plan", so we need to go through it first.
     * m_importCloseHandler (users may be asked, "There is also N that has not been processed. Do I really need to turn it off?").
     * In the normal deduplication mode, no additional actions are performed and the original open state is maintained.
     */
    void closeEvent(QCloseEvent *ev) override;

private:
    /*
     * Close the window and finish (all logic of the original closeEvent, excluding accept/ignore decision).
     * Return false = Import grooming session requires "stay in window" (KeepOpen).
     *
     * Both closed paths go here:
     *   · close()/Alt+F4  -> closeEvent;
     * · LiteWindow's close button (requestClose -> hide + closed) -> closed signal,
     * At this time, the window has been hidden, and KeepOpen wants to show() himself to come back.
     */
    bool runCloseSequence();
    /* When closeEvent has already passed the end, avoid running closed() again. */
    bool m_closeSequenceDone = false;

private slots:
    // Designer slots
    void on_btn_previous_clicked();
    void on_btn_rm_a_clicked();
    void on_btn_rm_b_clicked();
    void on_btn_rm_both_clicked();
    void on_btn_jmp_clicked();
    void on_btn_auto_rm_clicked();
    void on_btn_clear_clicked();
    void on_sb_pixdiff_valueChanged(double v);
    void on_sb_area_valueChanged(double v);

    // internal
    void computeAllPixelDiffsAndResort(int epoch);// external lock
    void onWorkerScanProgress(int done, int total);
    void onWorkerScanFinished(const QVector<FileEntry>& files,int epoch);
    /*
     * After scanning SHA, write the result back to current_sha256.json according to the input root.
     * Only add/update image entries; non-images are handled by build cache / binary deduplication.
     */
    void writeShaSnapshotsFromScan();
    void onWorkerLog(const QString &msg);

    void onDisplayImagePainted(quint64 serial);
    void onDisplayLeftClicked();
    void onDisplayRightClicked();

    void on_btn_stop_clicked();

    /* ===== DuplicatePairListView Interaction ===== */
    void onPairActivated(int pairIndex);
    void onInvalidPairActivated(int pairIndex, bool preferA);
    void onPairListLazyLoad(const QVector<int> &pairIndices);
    void onPairListBatchAction(const QVector<int> &pairIndices, int actionType);
    /* Right-click menu: only affects the pair of right-clicks */
    void onPairListPairAction(int pairIndex, int actionType);

    void on_btn_jump_this_file_clicked();

    void on_btn_next_clicked();

    /* End the current task and start the leader of the team; when there is no active task, start the leader of the team directly. */
    void on_btn_next_task_clicked();

private:
    /*
     * Public implementation of load()/loadImportSession().
     * The only extra thing is importMode:, which determines FileOpMode and "whether to notify the session when closing the window".
     * Note that nowStr() cannot be called here - it is a static function in .cpp, and this function is a template
     * (Instantiated in the caller TU), so use QDateTime directly.
     */
    template <typename FolderList>
    void beginLoad(const FolderList &folders, bool importMode)
    {
        ++m_sessionSerial;         // Session code: Consumers judge based on this "the window is still my time load"
        /*
         * Report the session generation first, and then do the heavy work later; only report the import sorting.
         *
         * The order is critical: the external session must record the number as soon as it is determined, so that it can be used in
         * "The window was closed as soon as load finished", the window closing signal is recognized in this timing sequence.
         *
         * Unable to report for ordinary deduplication: Import sorting may be waiting in the window queue. At this time, once
         * The session code of ordinary deduplication (or remove cover) will be mistaken as the "session code imported this time".
         * The wrong plan may be executed when closing the window. Ordinary load turns off windowClosed.
         */
        if (importMode)
            emit importSessionStarted(m_sessionSerial);
        m_sessionActive = true;    // The queue determines "whether the window is busy or not" based on this.
        m_explicitPairs.clear();   // Normal/import session without explicit file pair
        m_explicitStates.clear();
        m_fileOpMode = importMode ? FileOpMode::Deferred : FileOpMode::Immediate;
        m_importSessionActive = importMode;
        m_importScanDone.store(false, std::memory_order_relaxed);

        std::unique_lock<std::shared_mutex> lk(m_mutex);
        m_dataEpoch.fetch_add(1, std::memory_order_relaxed);
        clearState();
        openSessionLog(importMode ? QStringLiteral("import") : QStringLiteral("scan"));
        logLine(QStringLiteral("Scan %1 folder(s)").arg(folders.size()));
        setProgressPhaseScanning();   // The first layer: green, indicating the pHash/ORB scanning progress
        m_worker->startScan(folders,m_dataEpoch);// epoch is incremented as this function is called
    }

    Ui::ImageDeduplicateWindow ui;
    DedupImageDisplayWidget *m_display = nullptr;
    DuplicatePairListView *m_pairList = nullptr;

    /* ===== Import finishing (Deferred) mode status ===== */
    FileOpMode m_fileOpMode = FileOpMode::Immediate;
    /* Whether load is importing the finishing session this time (deciding whether closeEvent should notify the session) */
    bool m_importSessionActive = false;
    /* Session code: load* +1 each time, see sessionSerial() */
    quint64 m_sessionSerial = 0;

    /* ===== Task queue (see enqueueSession) ===== */
    struct SessionRequest {
        QString label;
        std::function<void()> start;
    };
    QQueue<SessionRequest> m_sessionQueue;
    QString m_currentSessionLabel;
    /* load* is followed by true, closeEvent is preceded by false and pump is preceded by */
    bool    m_sessionActive = false;
    void pumpSessionQueue();
    void updateSessionQueueUi();
    /*
     * clear A/B group session for file (see loadZipCompareSession).
     * It only affects pair building/positioning/sorting, and does not affect the "execution only after closing the window" mechanism of Deferred.
     */
    bool m_zipCompareMode = false;
    /* Query hook before closing the window, see setImportCloseHandler() */
    std::function<ImportCloseResult()> m_importCloseHandler = nullptr;
    /* Explicit A/B pair (path) of remove cover; buildPairsFromFiles does not participate when it is not empty */
    QVector<QPair<QString, QString>> m_explicitPairs;
    /* tag merge: judgment is passed in together with the explicit pair; when the same batch is reopened, it will only be used and no rescan will be performed. */
    QVector<PairInitialState> m_explicitStates;
    /*
     * Pixel-diff results keyed by path + size + mtime on both sides. Reloading a
     * batch (or adding files to it) must not recompute 30k pairs that have not
     * changed; the value is only a number, the memory cost is tiny.
     */
    QHash<QString,double> m_pixDiffCache;
    QMutex m_pixDiffCacheMutex;
    /* Candidate image scanning + whether pairing is completed (worker is set when the scan ends) */
    std::atomic<bool> m_importScanDone{false};
    /* Splitter for decisionSeq (see PairInfo::decisionSeq) */
    std::atomic<int> m_decisionSeq{0};

    /* Suppression flag when synchronization is selected in the list (programmatic jumps do not trigger jumps in turn) */
    bool m_suppressListActivation = false;

    /* ===== Progress bar (two layers) ===== */
    /*
     * First layer: green chunk = pHash/ORB scanning progress;
     * Second layer: After setting the state="pix_diff_caculating" attribute, the background turns green and chunk turns yellow-green.
     * The pixel diff stage progress is expressed as the proportion of the calculated pair number.
     */
    void setProgressPhaseScanning();
    void setProgressPhasePixelDiff();
    /* Refresh the progress on the UI thread (called by the background thread, which will be queued to the UI thread internally) */
    void requestProgressRefresh(bool scanning, int done, int total);
    /* Should only be called in the UI thread: Set the value of the progress bar/state attribute and refresh the style */
    void applyProgressValue(const QString &state, int done, int total);

    /*
     * Atomic counting for second-level progress (to avoid repeated locking in background tasks that already hold locks).
     * done = The number of pair of pixel diff has been calculated;
     * expected = The number of pair "actually accepted".
     * The reason why m_pairs.size() cannot be used as the total number: some pair have already been calculated when joining the team and will be skipped.
     * There is also pair that will be filtered by the deduplication queue. If the entire table size is used as the denominator, the progress will never reach 100%.
     */
    std::atomic<int> m_pixDiffDoneCount{0};
    /* The pix diff phase in the half-selected mode is only started once (start at the end of the scan, do not start again after the direction is set) */
    bool m_pixDiffPhaseStarted = false;
    std::atomic<int> m_pixDiffExpectedCount{0};
    /* Merge buffer of background thread progress report: only retain the latest value + at most one pending refresh event */
    std::atomic<int>  m_progressDone{0};
    std::atomic<int>  m_progressTotal{0};
    std::atomic<int>  m_progressState{0};            // 0=Scan stage 1=pixel diff stage
    std::atomic<bool> m_progressRefreshScheduled{false};

    /*
     * Internal deduplication is now [set individually according to the input directory] (cb_internal_x: for each directory
     * Unchecked/Half checked/Full checked = 0/1/2), so there is no global switch here anymore.
     * For rules, see the pairing judgment in FileEntry::internalMode and buildPairsFromFiles.
     */
    /*
     * prefetch: Calculates the window radius of the overlay / pixdiff / display image (0 = no prefetching, 1 = 1 in each direction).
     * This is the only memory/prefetch speed trade-off - for every additional pair there are two more copies of full resolution
     * "Display image after alignment". The original resolution will be used for duplication checking and comparison without any downsampling.
     */
    int m_prefetchWindow = 2;

    /* ===== Display image cache (prefetch window) ===== */
    /*
     * Only cache aligned images within the "prefetch window" (see collectPrefetchWindowPairs for window rules):
     * - displayPair uses the cache first (zero decoding and zero scaling), and only constructs it on-site and stuffs it into the cache if it misses;
     * - When the window slides, items falling outside the window will be released immediately.
     * This not only retains the acceleration effect of "press pair cache display image", but will not let the pixel diff stage
     * Store all full-resolution images of pair in memory. The window size is m_prefetchWindow.
     */

    /* The displayed image exists in PairInfo::displayPairA/B; this QHash is just pairIndex-> Whether there is a cached index */
    QHash<int, bool> m_displayCacheIndex;
    std::mutex m_displayCacheMutex;                 // Independent lock, don’t mix it with m_mutex/stateMutex

    /*
     * pair: index in background prefetching -> dispatch time (milliseconds, m_displayCacheMutex protection).
     *
     * It is not enough to just remember "are you flying or not", you also need to remember "how long you have been flying": sortPairsFromIndex will be rearranged
     * m_pairs, the one holding the old subscript during the flight mission. Clear the collection directly when rescheduling (the old task subscript has been
     * It makes no sense, let it exit naturally); if there is any omission, exceed the mark of kDisplayPrefetchStaleMs
     * It will be redistributed as an old mark and will not permanently block the pair of pictures.
     */
    static constexpr qint64 kDisplayPrefetchStaleMs = 20000;
    QHash<int, qint64> m_displayPrefetchInFlight;

    /* Get the cached display image; if hit, return true */
    bool getDisplayCache(int pairIndex, QImage &outA, QImage &outB);
    /* Write cache display (write to PairInfo::displayPairA/B) */
    void putDisplayCache(int pairIndex, const QImage &imgA, const QImage &imgB);
    /* Mark/Unmark "This pair is being prefetched in the background" (used to avoid repeated dispatch of the same pair) */
    bool markDisplayPrefetchInFlight(int pairIndex);
    void clearDisplayPrefetchInFlight(int pairIndex);
    /* Cropping by window: Keep the ones in keepPairs, and release the rest immediately */
    void pruneDisplayCache(const QSet<int> &keepPairs);
    /* Clear the entire display cache (add m_mutex yourself) */
    void clearDisplayCache();
    /*
     * Only clear the display image in PairInfo and do not touch m_mutex.
     * The caller must already hold m_mutex (either shared or exclusive) - this is the case with clearState().
     */
    void clearDisplayPairImagesLocked();
    /*
     * Collect the pair index within the prefetch window (the caller must already hold the m_mutex shared lock):
     * Forward m_prefetchWindow Pending (to be processed next);
     * Backward m_prefetchWindow non-Invalid (the one we just processed, previous must be able to open in seconds).
     * The files at both ends must still be in place.
     */
    QVector<int> collectPrefetchWindowPairs(int centerIndex) const;
    /* Collect all "displayable" pair subscripts in the window; now directly reuse the above rules */
    QVector<int> collectDisplayWindowPairs(int centerIndex) const;
    /*
     * The background prepares the display image for pair in the window.
     *
     * windowPairs is calculated and passed in by the caller when holding m_mutex——
     * This function will never touch m_mutex / currentIndexMutex,
     * Because it may be called by displayPairByIndex while holding currentIndexMutex,
     * Once you get m_mutex/cacheMutex here, it will cause lock order reversal and deadlock with the background sorting thread.
     * The background task will re-take m_mutex as a snapshot.
     */
    void prefetchDisplayWindow(const QVector<int> &windowPairs, int epoch);
    /*
     * The background prepares the display image of a single pair (decoding + original resolution alignment + conversion to QImage + write cache),
     * After completion, return to the UI thread to change the image (applyDisplayImagesFromCache).
     * Repeated calls to the same pair will be blocked by the in-flight mark and will not be dispatched repeatedly.
     * Thread-safe, can be called from any thread (only tasks are started internally, not blocked).
     */
    void prepareDisplayPairAsync(int pairIndex, int epoch);

    // data
    std::vector<FileEntry> m_files;
    std::vector<std::shared_ptr<PairInfo>> m_pairs;

    std::shared_mutex m_mutex;
    std::mutex cacheMutex;// Cache lock, locked when accessing cachedFileIndices and cachedFileIndices_forPixCompute
    std::mutex currentIndexMutex;
    int m_currentIndex = -1; // index into m_pairs

    /*
     * When cutting the image, the display image of the target pair is not ready yet: stop here first, wait for the background to be loaded before actually switching.
     * Otherwise, the screen still retains the previous pair of pictures, and remove A/B has been applied to the new pair——
     * What the user sees is not the same pair as what is actually deleted (it may be deleted by mistake). -1 means there is no target to switch to.
     * Only read and write in UI thread.
     */
    int  m_pendingDisplayIndex = -1;
    int  m_pendingDisplayEpoch = -1;
    /* pair: that has loaded a timeout allows "forced release" (displaying blank) to avoid bad pictures that permanently block people. */
    QSet<int> m_displayLoadFailedIndices;

    /*
     * Whether the currently displayed pair is in the "picture cannot be displayed" state (display area blank + corner mark prompt).
     *
     * This state must be maintained together with m_currentIndex:
     * · displayPair hits the cache/background image supplement successfully -> false
     * · Decoding failed / no image submitted for 3 seconds / files on both sides are gone -> true
     * onDisplayImagePainted Use this to decide whether to add "Picture cannot be displayed" in the corner mark;
     * Otherwise, the paint of the blank image will brush the corner mark back to the ordinary "A · pair N / M",
     * Users can't tell whether "this picture is black" or "this pair has no picture".
     * Only read and write in UI thread.
     */
    bool m_currentPairImageUnavailable = false;
    /*
     * The display area has been cleared, but the background is still loading (the screen has not been displayed for more than 3 seconds, but it has not reached the level of "failure").
     * Mutually exclusive with unavailable: one copy is "Loading" and the other is "Picture cannot be displayed".
     * It will come here when the thread pool queues/the disk is slow, and it cannot be regarded as a bad picture.
     */
    bool m_currentPairImageLoading = false;

    // display / viewport cache
    QPixmap m_pixA, m_pixB;

    std::set<int> cachedFileIndices;// The preload cache of displayPair, requestComputePixelForPair will also first check whether the cache exists in this folder
    /*
     * LRU cache of matrices used for pixel-diff computation.
     * computeAllPixelDiffsAndResort runs up to kPixDiffMaxWorkers concurrent
     * tasks, each needing 2 images, so capacity must be at least the worker
     * limit times 2; otherwise a freshly decoded image is evicted by another
     * worker and decoded again. One 32MP BGR image is about 93MB, so 16 slots
     * peak around 1.5GB only when all are 32MP and active.
     */
    LRUCache<int,int,16> cachedFileIndices_forPixCompute;
    bool findInCache(int index) {
        auto it = cachedFileIndices.find(index);
        if(it!=cachedFileIndices.end()){
            return true;
        }else
            return cachedFileIndices_forPixCompute.hasKey(index);
    }
    /*
     * Ensure that the matrix of fileIdx has been loaded. Hitting any cache protected by cacheMutex will directly return true.
     * mode: 0 = put in the preload cache (will be released uniformly by fileUnloadMat)
     * 1 = put into LRU for calculation of pix
     * excludeA/excludeB: These two subscripts must not be eliminated from LRU (they are in use)
     *
     * [Lock] This function manages cacheMutex by itself, and the caller [does not] hold cacheMutex.
     * It takes about 1 second to decode a 32MP image, so cacheMutex only covers two short table lookup/registration sections.
     * Decoding only occupies the file's own matMutex, and decoding of different files can be done in parallel.
     *
     * 【outMat】Optional. When it is not empty, return the matrix handle (cv::Mat is a reference count, after getting
     * Even if the cache evicts/releases it, the data is still valid).
     * The handle is taken from the critical section holding cacheMutex - this is necessary:
     * Otherwise, there is a window between "ensure returns" and "the caller reads m_mat by himself".
     * Other threads may just eliminate this subscript from LRU and replace it with releaseMat,
     * The caller will read an empty matrix - pixel diff and will misjudge it as "calculation failed (ratio=1)",
     * Display map prefetching will discard this pair directly. So wherever "ensure needs to use a matrix",
     * You must use outMat to get the handle. Do not read m_files[].m_mat by yourself.
     */
    bool ensureMatCached(int fileIdx, int mode, int excludeA = -1, int excludeB = -1,
                         cv::Mat *outMat = nullptr);
    /* Insert a subscript into the pix calculation LRU, and press LRU to eliminate it if necessary (avoid the preload cache and exclude) */
    void putPixComputeCache(int fileIdx, int excludeA = -1, int excludeB = -1);
    /* Clear pix to calculate LRU, and actually release the matrices that are no longer referenced by the preload cache. */
    void releaseAllPixComputeCache(int excludeA = -1, int excludeB = -1);
    /* Record once put into pix to calculate the subscript of LRU (for precise release) */
    std::set<int> trackedPixCacheIndices;

    /*
     * Freeze progress accounting (atomic, background thread will read).
     *
     * Concurrency in the main stage worker After all completion, true: At this time, the numerator and denominator are equal, and the progress should be
     * 100%. The following "final calculation" is the repair of the failed task, and should not be changed expected/done,
     * Otherwise, the progress bar will jump repeatedly between 99%/100%, and the recalculation itself may last for tens of seconds.
     */
    std::atomic<bool> m_pixDiffProgressFrozen{false};

    /*
     * Whether the batch phase (concurrent segment of computeAllPixelDiffsAndResort) is running.
     *
     * The number of tasks in this stage is known before starting work, and the denominator is set at once (see
     * m_pixDiffExpectedCount); Each task cannot be +1, otherwise the denominator will increase with the numerator,
     * The progress will always stop at ~99%. All calculations during this flag do not modify the denominator.
     */
    std::atomic<bool> m_pixDiffBulkPhase{false};

    /*
     * "Display image is not ready yet" which pair was last recorded in this log.
     * The same pair is only remembered once to prevent users from repeatedly swiping the screen every time they press a key.
     */
    int m_displayNotReadyLoggedIndex = -1;

    bool m_showingA = true;

    /*
     * "What number pixmap am I waiting for to appear on the screen" (0 = not waiting).
     *
     * DedupImageDisplayWidget::setPixmap returns the self-increasing serial number, paintEvent then returns the current serial number
     * Send it back together. Only when the two sides are aligned can we be sure that "this frame on the screen is the picture I just replaced."
     * Use self-increasing serial numbers instead of counters: only confirm when the serial number returned by paint matches the picture just replaced
     * On the screen, corner mark or partial redraw will not misunderstand the lock button and clear "switching".
     */
    quint64 m_awaitingPaintSerial = 0;

    /*
     * "The information of this pair has not been backfilled yet" mark (only read and written in the UI thread).
     *
     * When cutting pictures, first clear the sidebar and lock the buttons (the screen is still the previous pair of pictures, and any numbers/buttons are
     * It may be acting on the wrong picture), wait until the new picture paint comes out (onDisplayImagePainted)
     * Backfill the sidebar and unlock it. cacheHit's fast picture cutting also follows the same path - large picture + continuous high-speed switching
     * It is this frame paint that is stuck. If it is not locked, the user may press remove at the moment "the picture is still old".
     */
    bool m_switchInfoPending = false;

    // thresholds (tweakable)
    int m_pHashThreshold = 6;
    int m_dHashThreshold = 1;
    /*
     * ===== ORB Two criteria for weight judgment =====
     * Using geometric check (similarity transformation + RANSAC), both conditions are met at the same time:
     * · Number of internal points >= m_orbMinInliers - Exclude degenerate solutions with too few points that only form a line
     * · Interior points/hits >= m_orbMinInlierRatio - exclude candidates with many but geometrically contradictory hits
     * The numerical value comes from actual measurement, see the OrbVerifyOptions note in deduputils.h.
     */
    int    m_orbMinInliers     = 30;
    double m_orbMinInlierRatio = 0.55;
    double m_pixdiffThreshold = 0.00000001;
    double m_areaThreshold = 0.000001;

    // worker (assume this exists and scans; uses std::thread internally)
    class DedupWorker *m_worker = nullptr;

    struct TaskQueue {
        std::queue<std::shared_ptr<PairInfo>> q;
        std::mutex mtx;
        std::condition_variable cv;
        bool finished = false;
    };

    TaskQueue m_queue;
    QThreadPool *m_pixelThreadPool = nullptr;
    /*
     * Display graph prefetch dedicated pool (2 threads). It must be the window's own pool, waitForDone in the destructor
     * In order to wait for the flying prefetch task to exit before destroying the member.
     */
    QThreadPool *m_prefetchPool = nullptr;
    /* No more new background dispatches will be accepted after destruction begins (see ~ImageDeduplicateWindow) */
    std::atomic<bool> m_tearingDown{false};
    // track queued/processing pixel tasks
    std::mutex m_pixelQueuedMutex;
    std::unordered_set<std::shared_ptr<PairInfo>> m_pixelQueued;
    // runtime flags controlled by MainWindow's checkboxes
    std::atomic<bool> m_enablePixelDiff{true};
    std::atomic<int> m_dataEpoch{0};

    // helpers
    void clearState();// Should be locked externally
    void sortPairsFromIndex(int startIndex,int epoch);
    /*
     * The sorting weight of the directory group (the directory pair composed of the **direct parent directory** of each of the two pictures A and B).
     * The caller must already hold m_mutex.
     *
     * key = pairDirSortKey() (normalized in the same way as dirPairKeyOf(), but the granularity is
     * Directly under the parent directory, not the top-level subdirectory), with covered/avgBest in the value,
     * Use score() when sorting from large to small. For the scoring rules, see foldergroup.h (pure function, with single test).
     */
    QHash<QString, foldergroup::Stat> folderGroupStats() const;
    /* Directory pairs that have been skipped (jump) -> Directory pair key set (direction independent) */
    QSet<QString> jumpedFolderPairKeys() const;
    /*
     * Remove the image pairs between the "directory pairs identified by jump" from m_pairs and return the number of removals.
     *
     * Semantics: jump is pressed in FolderCompareWidget = no comparison is made between these two directories.
     * It is not "leaving it for scatter plot processing later"; otherwise the user still needs to read it one by one, which means jump does not take effect.
     *
     * The caller must already hold m_mutex (exclusively). Called only once at the end of a directory decision.
     */
    int dropPairsBetweenJumpedFolders();
    /* Directory group sorted log deduplication signatures (the same order is not repeated) */
    QString m_lastFolderRankLog;
    void buildPairsFromFiles(int epoch); // forms m_pairs & m_pairOrder using pHash/dHash criteria should be externally locked
    /* remove cover: Press m_explicitPairs to directly build pair (without threshold filtering) and should be locked externally */
    void buildPairsFromExplicitList(int epoch);
    /// Adds new pairs (and scans only new files) to the loaded explicit batch.
    bool appendPairsIncremental(const QVector<QPair<QString, QString>> &pairs,
                                const QVector<PairInitialState> &states);
    /// Scans only `paths` with a temporary worker; blocking, used when a batch
    /// grows by a few files and a full reload would be out of proportion.
    bool scanNewFilesSync(const QStringList &paths, QVector<FileEntry> *out);
    std::vector<int> collectPrefetchPairIndices(int centerIndex);
    /*
     * Jump to the specified pair and refresh the main display area.
     * listScrollMode: Selected synchronization passed to the list.
     * The user directly clicks in the list -> ScrollNever (do not move his scroll position);
     * Button/shortcut key/automatically advance after batch -> ScrollAlways (the target may be far away and needs to be rolled over).
     * Should be externally locked (including index lock).
     */
    void displayPairByIndex(int index,int epoch,
                            DuplicatePairListView::ScrollMode listScrollMode
                                = DuplicatePairListView::ScrollAlways);
    void displayPair(std::shared_ptr<PairInfo> pairptr,int epoch);
    /*
     * After preparing the display image of "currently displayed pair" in the background, return to the UI thread to replace the image.
     * If pairIndex cannot match m_currentIndex (the user has already removed it), just discard it.
     */
    void applyDisplayImagesFromCache(int pairIndex, int epoch);
    /*
     * The only ending point is when the display image cannot be obtained (decoding failed/file does not exist/timed out).
     *
     * The display area must be blank, and the previous pair of pictures cannot be left: otherwise the user looks at A and presses remove,
     * What was deleted was B pointed to by currentIndex.
     *
     * Called by the background task through QueuedConnection; detail will be logged.
     * Only called in UI thread.
     */
    void onDisplayPairLoadFailed(int pairIndex, int epoch, const QString &detail);
    /*
     * Clear the display area + mark the corner icon/sidebar as "Picture cannot be displayed" or "Loading".
     * The caller must already hold the m_mutex shared lock (this is how it is adjusted in displayPair),
     * Or in the UI thread and make sure there is no background change to m_files (3 seconds back-up/failure callback).
     * Without waiting, paint: clearing will take effect synchronously, and the subsequent paint will only help confirm the status.
     *
     * stillLoading=true: The background task is still running, but the screen does not appear for more than 3 seconds——
     * The screen must also be cleared (no one pair left), but the copy is "Loading" and cannot scare users into deleting the picture.
     */
    void showPairImagesUnavailable(int pairIndex, const QString &detail,
                                   bool stillLoading = false);
    /*
     * The timeout/failure log contains the A/B path for this pair.
     * Only used in the timer callback (get the m_mutex shared lock yourself), and cannot be called from a context that already holds the lock.
     */
    QString displayPairPathsForLog(int pairIndex);
    /*
     * Synchronize the "preload file cache" (cachedFileIndices): load the missing files within the window and release the large files outside the window.
     * The caller must already hold cacheMutex.
     * The real loading/release is originally thrown to m_pixelThreadPool, so this section can be moved to the background as a whole.
     */
    void syncFileCacheForWindowLocked(const std::unordered_set<int> &neededFileIndices, int epoch);
    /*
     * Each time the image is cut, it is incremented: the file cache synchronization that is postponed to the background relies on it to determine "whether it is out of date."
     * Outdated ones are skipped directly to avoid using an old window collection to load/release.
     */
    std::atomic<int> m_fileCacheSyncSeq{0};
    void computePixelForPair(std::shared_ptr<PairInfo> pairptr,int epoch);
    void requestComputePixelForPair(std::shared_ptr<PairInfo> pairptr,int epoch);
    void computePixelForPairCore(std::shared_ptr<PairInfo> pairptr,int epoch);
    /*
     * pixel diff Unified ending of failure: accumulating failure count, writing log (visible on the interface),
     * Determines whether to "continue retrying" or "lock to 1 and stop retrying". Returning true means it has been locked to 1.
     */
    bool handlePixelDiffFailure(std::shared_ptr<PairInfo> pairptr, const QString &reason);
    /*
     * pixel diff After the result is obtained, the result is sent back to UI (background thread call, internal queue delivery):
     * Refresh the corresponding row in the list + (if this pair is displayed) the information panel.
     */
    void notifyPixelDiffUpdated(std::shared_ptr<PairInfo> pairptr, int epoch);
    int findNextPending(int fromOrderIndex = -1);// Should be locked externally
    void applyActionToPair(std::shared_ptr<PairInfo> pairptr, ActionRecord::Type type,
                           QVector<int>* changedRows = nullptr);// Should be locked externally
    /* Restore pair to Pending:. Move the files that have been moved to duplicate back, and set the status back to Pending. */
    /*
     * Restore the pair to Pending (and move back the files originally moved into duplicate).
     *
     * It is only valid for the pair "I have made my own decision" - the pair Invalid cannot go here:
     * Its files were moved by [another pair]. Restoring here will undo the remove of that pair.
     * (The file is returned to its original position and the related pair is changed to Pending again), but the status of that pair is still at RemovedA/B.
     * The disk and the list no longer match. Returning false indicates rejection.
     */
    bool restorePairToPending(std::shared_ptr<PairInfo> pairptr);// Should be locked externally
    void markRelatedPairsValidState(const FileEntry& file,std::shared_ptr<PairInfo> currentPair, bool valid, QVector<int>* changedRows = nullptr);// Mark all other image pairs containing file as invalid (when valid=false)

    /* ===== File movement is asynchronous (remove/ restored physical rename no longer blocks the UI thread) ===== */
    /*
     * A pending file move. The UI thread only does "optimistic updates" (change FileEntry to currentPath/
     * inDuplicate and pair status), physical rename is executed serially by a single thread pool ——
     * Single thread ensures that operations on the same file are executed strictly in the order in which they are queued and will not step on each other.
     */
    struct PendingFileOp {
        int fileIdx = -1;
        QString from;        // The location where the file should be during execution (also the basis for rollback on failure)
        QString to;          // Target location
        bool restore = false;    // true: duplicate -> original position; false: original position -> duplicate
        int epoch = 0;           // Data Generation: The results of expired tasks are directly discarded
        // The context used to roll back the pair state on failure (rollback only when the state still stays at the optimistic value)
        std::shared_ptr<PairInfo> pair;
        int optimisticState = -1;    // PairState integer value optimistically written when joining the queue, -1 means no rollback state is required
        int rollbackState = -1;      // The state written back on failure (the old state before enqueuing)
    };
    std::deque<PendingFileOp> m_fileOpQueue;    // FIFO queue (protected by m_fileOpMutex)
    std::set<int> m_fileOpInFlight;             // There is fileIdx operating in transit (correct the judgment of exists())
    /*
     * A target path that has been "reserved" by an operation in transit.
     * moveToDuplicate When generating a unique file name, you need to check whether the disk exists, but the file has not been moved there yet.
     * Just checking the disk will cause both files to calculate the same target name. Here, the scheduled path is also included in the conflict judgment.
     */
    std::set<QString> m_fileOpReservedTargets;
    mutable std::mutex m_fileOpMutex;// mutable:hasPendingFileOp is the const method. You need to check the in-transit table in the context of const
    QThreadPool *m_fileOpPool = nullptr;        // maxThreadCount=1, serial execution
    bool m_fileOpWorkerActive = false;          // Whether there is already an execution thread consuming the queue (protected by m_fileOpMutex)
    /*
     * The single pair of actions has been submitted and is waiting for the pair rename to be settled in the background (nullptr = not waiting).
     *
     * remove is an optimistic update (state is first changed to Removed*, and the files are moved in the background). Everything is produced
     * Single pairs of actions in file operations use this mark to suspend "forward": the file will be forwarded only if the disk is successful, and will be forwarded if it fails.
     * Just stay in place (play Error tone + log) and be retried or skipped by the user. Otherwise rename fails
     * (Commonly when the display/thumbnail thread still opens the file, causing a sharing conflict), the status will roll back to
     * Pending, and the user has gone to the back, leaving a message "It looks like Pending but it has actually been processed."
     * pair of orphans.
     */
    std::shared_ptr<PairInfo> m_awaitFileOpPair;
    /*
     * There are still several file operations for each pair that have not been finalized (remove both = 2).
     * Only read and write in UI thread: enqueueFileOp / handleFileOpResult are all in UI thread.
     */
    QHash<const PairInfo *, int> m_pairFileOpsInFlight;
    /* Whether the file has unfinished movement operations (for use by exists() decisions) */
    bool hasPendingFileOp(int fileIdx) const;
    /* Enqueue an operation and (if necessary) wake up the execution thread */
    void enqueueFileOp(const PendingFileOp &op);
    /* Background serial execution: physical rename + result return UI thread */
    void executeFileOps();
    /* UI thread processing execution result: rollback FileEntry / pair status and report error when failure occurs */
    void handleFileOpResult(const PendingFileOp &op, bool ok,
                            const QString &err, const QStringList &notes);

    /*
     * Move files to duplicate directory / restore from duplicate.
     * These two functions are now only responsible for "planning + optimistic update FileEntry + enqueue", and physical rename is executed by the background pool.
     * So the UI thread will no longer be stuck by moving large files across disks.
     * Returning false only means "cannot even make plans" (the parameters are illegal); returning true means it has been accepted.
     * Real failures are asynchronously rolled back and logged via handleFileOpResult.
     * ctxPair/optimisticState/rollbackState is used to roll back the pair state when it fails.
     * The caller must already hold m_mutex.
     */
    bool moveToDuplicate(int fileIdx, std::shared_ptr<PairInfo> ctxPair,
                         int optimisticState = -1, int rollbackState = -1);
    bool restoreFromDuplicate(int fileIdx, std::shared_ptr<PairInfo> ctxPair,
                              int optimisticState = -1, int rollbackState = -1);
    /*
     * Logging is split into two tiers:
     *   · logLine  -> concise readable line in the window's own pte_log + full line in the
     *                 detailed session log file under <temp>/dedup_window/;
     *   · logDetail -> detailed session log file only (verbose internals, navigation/echo
     *                 noise): never appended to pte_log.
     * Both still emit logMessage(line, level) for compatibility. level: 0=Info 1=Detail
     * 2=Good 3=Warning 4=Error. pte_log strips the leading "[yyyy-MM-dd HH:mm:ss]"
     * timestamp (the file carries its own time+level prefix).
     */
    void logLine(const QString &s, bool isAuto = false, int level = 0);
    void logDetail(const QString &s, bool isAuto = false, int level = 0);
    void openSessionLog(const QString &tag);
    void writeDetailedLog(const QString &line, int level);
    void appendPanelLog(const QString &line);
    void updateInfoPanelForPair(std::shared_ptr<PairInfo> p, bool showingAisLeft);

    /*
     * 8 "change with current pair" fields (text + color) in the sidebar.
     *
     * Why do you have to calculate it first and post it later: The timing of posting must be "when the new picture is actually on the screen"
     * (onDisplayImagePainted), otherwise "old picture + new number" will appear. But in paintEvent
     * Cannot get m_mutex - background pix diff / sorting will hold the exclusive lock for a long time,
     * In the previous version, I used try_lock and gave up on backfilling if I couldn’t get it. As a result, the sidebar was completely empty (black).
     * And there will be no new paint after that, only A/B will be refilled.
     *
     * Now: In the [lock-holding context] (displayPair / toggleAB), first count the text as a pure string,
     * paint only does setText in the callback - it does not touch m_pairs / m_files at all, and does not require any locks.
     */
    struct InfoField { QString text; QString color; };   // color is empty = no color change
    QVector<InfoField> makeInfoFields(const std::shared_ptr<PairInfo> &p, bool showingAisLeft) const;
    void applyInfoFields(const QVector<InfoField> &fields);
    QVector<InfoField> m_pendingInfo;
    bool m_pendingInfoValid = false;

    /*
     * Picture cutting waiting period: clear the sidebar information + lock the seven operation buttons.
     *
     * Just "disable switching currentIndex" is not enough: the previous pair of pictures are still on the screen, and the user does not react.
     * The previous pair will be treated as the next pair (the next pair is loaded the moment remove is pressed,
     * The deleted one becomes another pair of files). So a strong reminder must be given during the waiting period——
     * The sidebar is cleared and all buttons are grayed out, and will not be restored until the new picture paint comes out.
     */
    void clearSideInfoForLoading();
    /*
     * The bottom line of the sidebar (lb_diff_rate is not usually used) is used as a status prompt:
     * "Switching: pair 12 / 340" ——The new picture has not yet appeared on the screen
     * "Loading timeout: pair 12" - give up
     * "" ——Normal state, clear
     *
     * If there is only a blank space left when the sidebar is cleared, it looks broken; give it a clear line of text,
     * The user then knows "this is waiting for the picture", not "there is a problem with the program".
     */
    void setPairLoadingHint(const QString &text);
    /*
     * Visible prompt when starting a switch (the line in the sidebar + the corner mark in the lower left corner of the display area).
     *
     * Both places are required because their "visibility" complements each other:
     * · The sidebar is only 300px wide, and your eyes don’t look there at all when you are in the middle of the picture;
     * · The corner marker is drawn on the drawing, but the user may have zoomed in and dragged it to another location.
     * The key is that these two prompts have nothing to do with "picture content" - when two adjacent pairs of pictures look exactly the same,
     * The picture itself cannot give a signal of "cut or not", we can only rely on them.
     */
    void beginPairSwitchHint(int pairIndex);
    /*
     * "Number of pairs/total pairs" displayed on the corner mark.
     * Store it in the member instead of reading it every time m_pairs.size():onDisplayImagePainted runs in
     * In paintEvent, m_pairs cannot be touched (background sorting can move it overall).
     */
    int m_displayPairNumber = 0;
    int m_displayPairTotal  = 0;
    void setPairActionButtonsEnabled(bool on);
    bool m_pairActionButtonsLocked = false;
    /* The available state before locking (restored to the original state when unlocked, do not erase the gray in the filter mode) */
    std::vector<std::pair<QPointer<QPushButton>, bool>> m_pairActionButtonsPrev;
    void updateWindowTitleAndBackground(bool showingAisLeft);
    void toggleAB(); // switch shown pixmap, preserve viewport should be externally locked

    /* ===== DuplicatePairListView related ===== */
    /* Rebuild the entire list with the current m_pairs */
    void rebuildPairList();// Should be locked externally
    /*
     * The synchronization list is selected to m_currentIndex (the caller must already hold currentIndexMutex).
     * scrollMode: See DuplicatePairListView::ScrollMode.
     * - Programmatic jump (button/shortcut key/jump to next Pending after batch) use ScrollAlways;
     * - Only use ScrollNever when "the selected state needs to keep up", and do not change the user's scroll position.
     */
    void syncPairListSelectionNoLock(DuplicatePairListView::ScrollMode scrollMode
                                         = DuplicatePairListView::ScrollAlways);
    /* Select m_currentIndex in the synchronization list (add currentIndexMutex yourself) */
    void syncPairListSelection(DuplicatePairListView::ScrollMode scrollMode
                                   = DuplicatePairListView::ScrollAlways);
    /* Ending when all pair are processed: m_currentIndex stops at the out-of-bounds position (the caller must hold currentIndexMutex) */
    void showNoMorePairs();// Should be externally locked (including currentIndexMutex)
    /*
     * Only refresh the row of a certain pair in the list (status/pixdiff/ indicator).
     * Single pair's button/shortcut key operation goes this way.
     */
    void refreshPairListRow(int pairIndex);
    /*
     * Only refresh "those rows that are really affected by this status change" (the pair of operations + the rows that were restored due to it Invalid/),
     * No full table rebuild.
     *
     * Why it is needed: rebuildPairList() in finalizePairStateChange() is O (full table),
     * Each button click in 35,000 pairs of sessions required the model to be rearranged - this was the only one-button operation
     * O (N) work is also the most suspicious source of "clicking the card for a long time". The row-level refresh is O (number of rows affected),
     * Usually single digit, and will not throw away the loaded thumbnail together with the scroll position.
     */
    void finalizePairStateChangeRows(const QVector<int> &rows,
                                     DuplicatePairListView::ScrollMode scrollMode);

    /* Move m_currentIndex back/forward by a "valid (not Invalid)" pair; does not include business actions */
    void goToNextPair();
    void goToPreviousPair();
    /*
     * Global navigation shortcut keys:
     * Ctrl+A -> Select **all rows** of the pair list on the right (filter = all filtered pairs)
     * ← / → -> Previous pair / Next pair (always affects the big picture in the middle, regardless of where the focus is)
     * Shift+← / → -> Previous / Next directory comparison area
     *
     * Returning true means "this button has been consumed", and the caller does not need to process it anymore.
     * Purpose: The window's own keyPressEvent and the event filter of the picture control/list share the same judgment.
     * Avoid the behavior of splitting the control by "disrecognizing the shortcut keys when the focus is on the button".
     */
    bool handleNavigationShortcut(QKeyEvent *ke);
    /* Select all rows in the list on the right (Ctrl+A); it does not affect where the focus is, and the selection set will always be given to the list */
    void selectAllPairsInList();
    /*
     * next variant of directory deduplication mode: jump to next Pending and "direct parent directory pair" and
     * The current pair is not the same -- that is, the next directory comparison area.
     * Ordinary next only moves one pair back. If there is still a string of pairs of the same directory in the same area, you have to press it many times;
     * Positioning/sorting takes priority based on directory pairs, so "area changed" can be determined using the directory key.
     */
    void goToNextFolderRegionPair();

    /*
     * Reverse "directory area jump": return to the lowest valid pair in the previous directory comparison area**
     * (Only required to be valid, not Pending - looking back is to look at the batch that has been processed).
     * When there is no valid pair in that area (all are deleted/invalid), it returns to the bottom row.
     * Shortcut key Shift+←, right click only on previous button (see folderregionjump.h for drop point rules).
     */
    void goToLastFolderRegionPair();
    /*
     * Apply an action to the "currently displayed pair" and advance to the next pending pair.
     * Four single-key operations (remove A/B/both/jump) share this path, with slow operation time-consuming logs.
     */
    void applyActionToCurrentPair(ActionRecord::Type type);
    /*
     * General access to buttons/shortcut keys: "Single pair" or "batch" is determined by the selection set of the list.
     *
     * · Selected pair > 1 -> batch process the entire selection (same implementation as the right-click batch menu),
     * Play "batch" prompt tone (bubble pop);
     * · Otherwise -> original applyActionToCurrentPair (only process the current pair),
     * Play the "single pair" prompt tone (pop).
     *
     * a/s/d/ spaces and four operation buttons are judged according to the selection, and only m_currentIndex will not be processed
     * As a result, only the pair on the screen will be processed after box selection.
     */
    void dispatchPairAction(ActionRecord::Type type);
    /*
     * When the directory direction has not been determined (FolderCompareWidget is on), all operations that will change the status/move files are prohibited.
     *
     * During this period, it is unclear who is on the left and who owns A/B, which is a complete duplicate. The file deleted now is probably the same
     * The one the user wants when he next selects "Keep B". Returning true means "it has been stopped and prompted."
     */
    bool blockedByFolderDecision(const QString &what);

    /*
     * The **right-click** menu of the operation button (btn_rm_a / btn_rm_b / btn_rm_both / btn_jmp).
     *
     * The left-click semantics remain unchanged (the pair remove A/B/both, jump), and the right-click only gives the button its own **
     * Scope variations – not a big “everything” menu:
     *
     * btn_rm_a: Filter: All pairs similar to the picture A | Remove A The entire directory (directory name)
     * btn_rm_b: Filter: All pairs similar to the picture B | Remove B The entire directory (directory name)
     * btn_rm_both: Filter: All pairs of A and B (after remove both) | Remove Both two directories
     *   btn_jmp     : Jump This File | Jump These Folders
     *
     * The shared bottom layer is still startSimilarityFilter / removeFolders / jumpForPair,
     * Just put the entrance on the button, and you don't have to run to find that row in the list when your hand is already on the button.
     */
    void setupActionButtonContextMenus();
    /* Right click on the button: role 0/1/2 = rm_a/rm_b/rm_both, 3 = jump, 4 = Directory area jump of next */
    void showPairButtonMenu(QWidget *button, int role, const QPoint &globalPos);

    /*
     * All snapshots needed for a right-click menu. **Take it in the lock** and don’t touch m_pairs during the pop-up menu——
     * The menu is a nested event loop, and popping up the menu while holding a lock will cause the background sorting/pixel thread to be blocked on the lock.
     *
     * [Why is the pair pointer still stored?]
     * Simply storing the subscript is not enough: the menu exec() is a nested event loop, during which the background sortPairsFromIndex
     * You can use the exclusive lock table to rearrange m_pairs. When the user clicks on the menu item, the same subscript is already pointed to
     * Another pair - "Remove A entire directory" will be amplified into the accidental deletion of a whole batch of irrelevant directories.
     * Therefore, when executing trigger, you must use shared_ptr to check the [current] subscript (see
     * indexOfPairPointer), instead of directly using the subscript at the moment when the menu pops up.
     */
    struct PairMenuCtx {
        int index = -1;
        std::shared_ptr<PairInfo> pair;        // The pair of right clicks (for reverse search)
        QVector<std::shared_ptr<PairInfo>> pairTargets;   // Batch target (for reverse checking)
        int state = 0;
        int cause = -1;                 // The pair that caused the failure invalidCauseForA-1
        QString pathA, pathB;
        QString dirA, dirB;             // The direct parent directory of each of the two pictures (lowercase canonical path)
        QString nameDirA, nameDirB;
        bool hasA = false, hasB = false;
        bool aGone = false, bGone = false;   // This side has entered duplicate
        bool inFilter = false, waitingFolder = false, filterSupported = false;
        bool invalid = false, folderOk = false, multi = false;
        bool aAlive = false, bAlive = false;   // This side is still in the same place (you can decide by downloading remove)
        bool canRestore = false;               // This pair has deleted pictures / has not been implicated and is invalid -> allow recovery
        int invalidMask = 0;            // Which side was removed by the other pair (see PairInfo::invalidMask)
        bool ownRemovedA = false, ownRemovedB = false;  // This pair itself removed A/B (composite state: Restore X)
        int causeA = -1, causeB = -1;   // Per-side causing pair index (-1 = none / not recorded)
        QVector<int> targets;
    };
    PairMenuCtx collectPairMenuCtx(int pairIndex, const QVector<int> &multiTargets);
    /*
     * Press the pair pointer to check the [current] subscript (menu trigger only).
     *
     * When the menu pops up, the background sorting may have rearranged the entire table m_pairs. I wrote it down at the moment the menu pops up.
     * The subscript is no longer trustworthy; the pair object pointed to by shared_ptr itself will not change, so use the pointer to check back.
     * Returning -1 indicates that this pair is no longer in m_pairs (has been eliminated/replaced), and the caller must give up the action.
     * Get the m_mutex shared lock internally, and [do not] hold the lock when calling.
     */
    int indexOfPairPointer(const std::shared_ptr<PairInfo> &p);
    QVector<int> indicesOfPairPointers(const QVector<std::shared_ptr<PairInfo>> &ps);

    /*
     * Right-click menu of list row: all options are **tiled into one column**, divided by separators
     * Remove A / Remove B / Remove Both / Jump / Status / Open / (When failed) The fault pair is seven sections.
     * pairIndex < 0 means "the currently displayed pair"; if there is more than one multiTargets, it will be processed in batches.
     */
    void showPairActionsMenu(int pairIndex, const QVector<int> &multiTargets,
                             QWidget *anchor, const QPoint &globalPos);
    void onPairListContextMenuRequested(int pairIndex, const QVector<int> &targets,
                                        const QPoint &globalPos);
    /*
     * The scope of Jump (pairIndex can be any pair in the list, not necessarily the currently displayed pair).
     * File: Jump all unprocessed pairs "containing this picture".
     * The currently displayed pair is determined by pressing [Which one is on the screen] (A/B can be switched with a space),
     * Other lines do not have the concept of "current display" and are fixed to A.
     * TwoFiles: Jump to all unprocessed pairs "containing any one of A or B"——
     * You can express clearly "Don't look at this picture or this picture again" at once.
     * There is no need to switch to A first and jump once, and then switch to B to jump once.
     * Folders: Jump all unprocessed pairs between the respective [direct parent directories] of these two pictures.
     */
    enum class JumpScope { File, TwoFiles, Folders };
    void jumpForPair(int pairIndex, JumpScope scope);

    /*
     * "Jump Pendings": Mark the selected pairs [still Pending] as Skipped.
     *
     * The difference between SetSkipped and batch (also the reason for its existence):
     * batch will also apply Skip to RemovedA/B/RemovedBoth - applyActionToPair
     * The Skip branch will smoothly [move back] the files that have been moved into duplicate (restoreIfNeeded),
     * It is equivalent to erasing the user's previous remove decision.
     * Here we only touch Pending: and remove and keep them as they are, not a single file is touched.
     */
    Q_INVOKABLE void jumpPendingPairs(const QVector<int> &pairIndices);

    /*
     * folder level remove (right-click menu "Remove A/B/Both: All unprocessed pairs between the two directories").
     *
     * The scope is exactly the same as Jump These Folders: the scope between the **direct parent directories** of each of the two pictures
     * All unprocessed pairs. The only difference is that the action is "delete" instead of "skip".
     * side: 0 = delete these pictures that fall in the A side directory, 1 = pictures that fall in the B side directory, 2 = delete both sides.
     */
    void removeFolders(int pairIndex, int side);

    /* ================= "Filter out all pairs similar to this picture" ================= */
    /*
     * There is only one design purpose: **Delete the entire family of "this picture + all versions similar to it" at once**.
     *
     * Scenario: I see an unwanted picture a, which has a "similar version" in several pairs (a-b, a-c, a-d...).
     * Directly remove both only takes away b in a-b, and the remaining a-c and a-d become a because a is gone.
     * Invalid can no longer be processed (this is "cannot be deleted cleanly").
     *
     * So the semantics of filtering are:
     *
     * 1) **When entering, immediately perform the action selected when entering on the original pair** (remove A / remove B / remove both).
     * No more "waiting to delete the anchor points when exiting" - that kind of delay keeps the original pair hanging on Pending, visible but unable to move.
     * The anchor point (the deleted picture) then becomes invalid in all sibling pairs, and the **other side** of those sibling pairs
     * Just the similar version to pack.
     * 2) List = all **other** pairs that have anchors and are still alive on the other side (the original pair is no longer listed: it has
     * Processed according to user's choice). The anchor point of each row is nailed to the A position, and the only action required is to delete B.
     * 3) **Only look at whether the other side is still there**, without looking at the status of this pair: InvalidA (the anchor point is deleted),
     * RemovedB, or even RemovedBoth pairs, as long as there is a living similar picture, it will be processed.
     * Otherwise, "entire family deletion" will inevitably leave a tail.
     * 4) **Do not filter** when there are no other members (or the other side of the pair has been deleted):
     * Directly perform actions on the original pair, give a prompt, and jump to the next Pending - an isolated pair is not necessary
     * Enter a "filter interface" with only one processable item.
     *
     * The same holds true when the anchor point itself is already in duplicate/ (screening a deleted picture):
     * Don't delete it again, just clean up the similar versions that are still alive. See filterMemberUsable().
     */
    enum FilterEntryMode {
        FilterFromA = 0,    // From remove A: The anchor point is the picture on the side of A
        FilterFromB = 1,    // From remove B: The anchor point is the picture on the side of B
        FilterFromBoth = 2  // From remove both to: A, B Both are anchor points
    };

    struct FilterMember {
        int  pairIndex = -1;   // m_pairs subscript
        int  anchorFile = -1;  // The picture in this row is pinned at A
        bool swapped = false;  // Did we change A/B (you need to change it back when exiting)
    };

    /*
     * Go to filter. Return true = Really entered the filtering interface;
     * false = Not entered (already in the filter / directory direction undecided / Deferred / no other members)——
     * In the last case, the original pair of actions has been executed and has advanced to the next Pending.
     * pairIndex is the right-click/current pair; mode see FilterEntryMode.
     */
    bool startSimilarityFilter(int pairIndex, FilterEntryMode mode);
    /*
     * Entrance to Shift+A / Shift+S / Shift+D: Use the currently displayed pair as the anchor point to enter the filter
     * (corresponds to FilterFromB / FilterFromBoth / FilterFromA respectively).
     *
     * Why only recognize m_currentIndex without looking at the list of multiple choices:
     * The filtering anchor point is "one picture" (filter both is two pictures), and the entire list will be reorganized into
     * "Contains pairs of this image"; multiple selection doesn't make sense here - that's the same as remove A/B/both
     * "Do it once for each selected pair" is exactly the opposite semantics.
     */
    void startFilterFromCurrentPair(FilterEntryMode mode);
    /*
     * Can a pair be screened (anchorFile is the picture to be pinned). **The caller must hold p->stateMutex. **
     * The only condition: **The other side is still there** (there is a similar picture that can be deleted). Regardless of the status of this pair——
     * Invalid, deleted one side, and even RemovedBoth must be listed as long as the other side is alive.
     */
    bool filterMemberUsable(const std::shared_ptr<PairInfo> &p, int anchorFile) const;
    /* Exchange a pair of A/B (together with state / invalidCause / removedMask) */
    void swapPairSides(const std::shared_ptr<PairInfo> &p);
    /* Implementation of remove B / remove both in filtering state (only move the "other side") */
    void filterApplyAction(ActionRecord::Type type);
    /*
     * Entrance to the action (right-click menu/single row) of "Only a certain row" in the filtering state.
     *
     * Why not reuse the text of onPairListPairAction: That path will be applyActionToPair,
     * And applyActionToPair regards RemoveA as "changing its mind" (restore the other side first).
     * The "other side" in the filter is the similar picture that was just deleted, and taking that path will bring it back.
     *
     * Allowed actions:
     * RemoveB / RemoveBoth -> Delete the other side (the anchor point has been deleted, both are equivalent)
     * Skip -> Skip this line: Undo the deleted side of this pair, mark it as Skipped
     * None -> Restore to Pending (undo the other side deleted by this bank)
     * RemoveA Not open: The anchor point has been processed. If you want to change your mind, please finished and change the original pair after exiting.
     */
    void filterPairAction(int pairIndex, ActionRecord::Type type);
    /*
     * D key in filter state: undo the "remove B" of the currently displayed row
     * (bring the other side deleted by this row back from duplicate) and stay in the filter.
     * Never exits the filter - exiting is Tab / the finished button.
     */
    void filterRestoreRemovedB();
    /*
     * Batch actions in filtering state (box select multiple lines -> right click / Ctrl+A and then press a/s/ space).
     * Only targets that "belong to the filtered set" are processed, and the rest are included in skipped; at the end, the list is refreshed uniformly.
     */
    void filterBatchAction(const QVector<int> &pairIndices, ActionRecord::Type type);
    /*
     * Delete the "other side" in the pos member (after pinning it at position B).
     * navigate: button/shortcut key path should automatically jump to the next processable item; the right-click path should not move the cursor.
     */
    bool filterRemoveOtherSide(int pos, bool navigate);
    /*
     * Skip the pos member: Undo the deleted other side of this pair, and the status is marked as Skipped.
     * The difference from "Restore to Pending" is only in the final state - the user presses the space button to mean "Don't watch this pair".
     * Not "put back on the pending queue". Returning false indicates that this row is not in the filtered collection.
     */
    bool filterSkipMember(int pos, bool navigate);
    /*
     * The bottom layer of "jump pair": undo the deleted side of [this pair] (move the file back from duplicate),
     * Then mark the status as Skipped (retain invalidMask, so it is displayed as "Skipped + InvalidA").
     *
     * The only difference from restorePairToPending is the finishing state. Both must be able to be
     * "Delete the invalid pair on the other side" is called. Do not hold p->stateMutex: internal lock when calling.
     * And call back markRelatedPairsValidState to correct the sibling pair.
     */
    bool markPairSkippedUndoingOwnRemoval(const std::shared_ptr<PairInfo> &p);
    /*
     * Remove only one side of a pair, bypassing the "restore the other side first" semantics of remove A/B.
     * changedRows (optional): Collect "other rows implicated in changing status" ——
     * Row-level refresh (updatePairRow) requires it, otherwise the sibling rows will not be updated until the next rebuild of the entire table.
     */
    bool removeSideOfPair(const std::shared_ptr<PairInfo> &p, bool sideA,
                          QVector<int> *changedRows = nullptr);
    /* Exit filtering: Swap back to A/B, restore the list and buttons, and return to the original position (the file action was completed as early as when entering) */
    void finishSimilarityFilter();
    /*
     * Restore one side that THIS pair removed itself (menu "Restore A/B").
     * Used for valid RemovedA/B/Both states and composite Invalid + RemovedX states;
     * clears only this side's own-removal bit and brings that file back from duplicate.
     */
    void restoreRemovedSide(int pairIndex, bool sideA);
    /* The position of the current subscript in the filtered collection; -1 means not present */
    int filterMemberPos(int pairIndex) const;
    /* In the filter set, search backward/forward from pos to find the next "can be processed" member; no return -1 */
    int nextActionableMember(int fromPos, int step) const;
    /*
     * Rebuild the filtered list (only members). The number of members is small. Directly rebuilding the entire table is better than calculating "who is involved in the failure" row by row.
     * It is easier and less likely to be missed: deleting a certain side will mark the brother lines that reference the same picture as Invalid.
     */
    void refreshFilterList();
    void updateFilterUi();   // Title/Button Copy

    struct PairFilterSession {
        bool active = false;
        FilterEntryMode mode = FilterFromA;
        /* This time’s anchor point (A side / B side / one on each side). They are all pictures that were "deleted upon entry" */
        QVector<int> anchorFiles;
        /* The pair when entering the screening (return to it when exiting; the action has already fallen on it when entering) */
        std::shared_ptr<PairInfo> originPair;
        int originPairIndex = -1;
        /* Only "other" pairs are included: the original pair is not included (reason see the large comment above) */
        std::vector<FilterMember> members;
    };
    PairFilterSession m_filter;

    /* ================= Half selection internal: directory level "collection priority" judgment ================= */
    /*
     * After the scan is completed (holding m_mutex) for each input directory internalMode==AcrossTopDirs
     * Do a pairwise comparison of top-level subdirectories: m_folderKeep can automatically determine the direction of writing;
     * It is necessary to manually enter m_folderManualViews, and then pop up FolderCompareWidget after scanning.
     */
    /* Whether it is in "directory deduplication mode" (there is a semi-checked input directory) */
    bool isFolderCompareMode() const;
    void analyzeInternalFolders();
    /* 4.1: Keep the collection side, and move the pictures that are completely duplicated on the subset side and the collection directly into duplicate */
    void autoMoveExactDuplicates();
    /*
     * Pairs with exactly the same pixels (pix diff == 0) but different bytes will [not] be automatically moved here——
     * They remain in the comparison list to be processed by the user's auto remove (leave the small / check mark
     * Fixed deletion (B), so that "which copy to keep" is decided by the user, and the processing results are also included in the manual attribution statistics.
     * For details, see the description of imagededuplicatewindow.cpp Lihara autoRemovePixelIdenticalPairs location.
     */
    /*
     * After manually setting the direction, remove the byte-level duplicate pairs that "now have direction" from the list and move them away.
     * (When the pairing is created, the manual directory pairs do not have a direction yet. At that time, they are created as usual)
     */
    int pruneDirectedExactDuplicates();
    /* Resource files (PSD/ZIP/GIF/MP4, etc.) are only binary deduplicated; auxiliary files are ignored. Returns the quantity removed */
    int  dedupeResourceFiles();
    /*
     * 4.2: Duplication ending - Determine whether to restore the complete duplicate files back to the subset side according to the number of removals on both sides.
     *
     * Trigger timing (only criterion): [Close the window] or [Enter the next round].
     * Deliberately not do it when "all pair have been processed": at that moment it only means that there is no Pending in the list.
     * It is entirely possible that the user has not finished (reviewing, filtering, changing their mind), and finalizing the decision in advance will lock subsequent operations.
     * (m_autoDupFinalized only runs once). Consistent with the judgment of deduplicate_import——
     * If you don't want to do anything else, just close the window. At this time, you still have to finish.
     *
     * uiRefresh=false is used to close the window/change the data set: At this time, the list will be destroyed or cleared immediately, and there is no need to rebuild and refresh.
     */
    void finalizeExactDuplicateOwnership(bool uiRefresh = true);
    /* Display the manual queue in sequence; when the queue is empty, apply the decision to the pair sort */
    void presentNextFolderCompare();
    /* After all directory directions are determined, image pairs are actually created/moved to duplicates/the first pair is displayed. */
    void finishFolderDecisionsAndBuildPairs();
    /* Record the reserved side of a pair of directories (dirKeep is the collection/reserved side) */
    void recordFolderDecision(const QString &dirKeep, const QString &dirSub);
    /* Undo the reserved side of a pair of directories (used when the user returns to the previous pair and is ready to reselect) */
    void clearFolderDecision(const QString &dirA, const QString &dirB);
    /* When two files belong to different top-level subdirectories of the same half-checked directory, return the reserved side of the directory pair; otherwise, it is empty */
    QString folderKeepDirFor(int fileIdxA, int fileIdxB) const;
    /* Let the "collection side" be ranked at the A position (normal mode only; Deferred/ importing and sorting does not change the semantics of A/B) */
    void applyFolderOrdering();
    QString topDirPathOfFile(int fileIdx) const;
    /*
     * The **direct parent directory** of the directory where the file is located (lowercase normalized path).
     * The sorting grouping key (pairDirSortKey) and area jump share the same caliber.
     * The path is empty/the subscript is out of bounds and an empty string is returned.
     */
    QString parentDirPathOfFile(int fileIdx) const;
    /* The number of recursive images in each top-level directory (the last level indicator used for placement) */
    QHash<QString, int> m_dirImageCount;
    /* Catalog-level quality score: Cumulative by duplicate pair (Quality > Size > Pixels) */
    QHash<QString, int> m_dirScore;
    /*
     * A/B placement of similar pairs of single sheets (prompt word §6):
     * Directory-level quality score > Compression quality > File size > Number of pixels > Path depth > Number of directory recursive images.
     *
     * Two places share it:
     * · buildPairsFromFiles() determines the initial A/B when establishing the pair;
     * · autoMoveExactDuplicates() determines which side to keep when "directory direction is not determined".
     */
    bool preferFileAsA(int ia, int ib) const;
    /*
     * "Group sorting key" of picture pairs in half-selected internal mode = A, B two pictures **each directly belongs to the parent directory**
     * Composed of directory pairs with normalized keys (direction independent).
     * Sort clustered regions and Jump These Folders / "Jump to next directory comparison region"
     * The same granularity must be used, otherwise the skipped "next area" will still be connected to the current area in the list.
     * An empty string means that at least one side cannot get the path (theoretically it cannot be reached), and it is ranked first.
     */
    QString pairDirSortKey(int fileIdxA, int fileIdxB) const;
    /*
     * After half-selecting the internal: directory direction and creating pair, calculate the remaining similar pairs pix diff at once.
     * Reorder. The caller must call in the "m_mutex is not held" state (a background thread will be built internally).
     */
    void startPixelDiffPhaseForFolderMode(int epoch);

    QHash<QString, QString> m_folderKeep;      // key = sorted "dirA|dirB" (lowercase) -> keep directory
    /*
     * The ORB geometric check result that has been calculated in this scan (key = (small subscript<<32)|large subscript).
     *
     * In the half-select mode, analyzeInternalFolders() has been used to determine "which directory is a collection" between directories.
     * Pictures run through verifyOrbPair in pairs (800x800 bidirectional kNN + RANSAC, single pair a few milliseconds),
     * Then buildPairsFromFiles() will calculate the same batch of pictures again - pure duplication of work.
     * Here, the first result is left for reuse during pair building (read-only, the pair building phase is parallel).
     * It must be cleared when changing the data set (the file subscript is invalid), see clearState().
     */
    QHash<quint64, dedup::OrbVerifyResult> m_orbVerifyCache;
    QVector<foldercompare::CompareView> m_folderManualViews;
    QVector<QPair<QString, QString>>    m_folderManualDirs;
    /* The subscript dropped by jump in the queue (the list on the left should display [jump]) */
    QSet<int>                           m_folderManualSkipped;
    int m_folderManualIndex = 0;
    /* true = Still waiting for the decision of FolderCompareWidget, no picture pairing or display is enabled at this time. */
    bool m_waitingFolderDecision = false;
    int  m_folderPendingEpoch = -1;
    /*
     * Exactly duplicate (identical bytes) images are not included in the image comparison list: they do not need to be viewed by humans.
     * When establishing a pair, only the candidates (buildPairsFromFiles) are collected. After scanning, move directly into duplicate according to the collection direction.
     */
    struct ExactDupMove {
        QString dirKey;        // Directory pair key
        bool    keepIsA = true; // keep Is the side the first in the pair?
        int     keepFileIdx = -1;   // Files on the collection/preservation side (leave them in place)
        int     movedFileIdx = -1;  // Files on the subset side (moved into duplicate)
        bool    moved = false;      // Whether it was really moved (move failed = no)
    };
    QVector<ExactDupMove>   m_exactDupMoves;
    QVector<QPair<int,int>> m_exactDupCandidates;   // (a,b) file subscript, bytes are exactly the same
    bool m_autoDupFinalized = false;
    /*
     * Completely repeat the second step of the ownership change: expel the original reservation side into duplicate.
     *
     * This step [cannot] directly join the team in finalizeExactDuplicateOwnership——
     * restoreFromDuplicate returns true only means "operation accepted", physical rename is in the background
     * Serial execution. When each of the two steps joins the team, if the physical relocation fails and the expulsion succeeds, the subset's share remains.
     * duplicate and the originally reserved copy were also added to duplicate, and this set of works disappeared from the workspace as a whole.
     * Eviction is now hung on the physical success callback of relocation (handleFileOpResult):
     * · Registration key = fileIdx to be moved back, value = keepFileIdx to be evicted;
     * · The physical relocation is successful -> this pops up and the eviction is executed;
     * · Physical relocation failed/data replacement (clearState cleared) -> give up the eviction and keep the status quo.
     * Only read and write in the UI thread (handleFileOpResult all returns to UI through QueuedConnection).
     */
    QHash<int,int> m_pendingEvictAfterRestore;
    FolderCompareWidget *m_folderCompareWidget = nullptr;
    /*
     * The overall ending after a state change: entire table reconstruction + synchronization of selected items + forced redrawing.
     * The caller must already hold m_mutex and currentIndexMutex.
     * Used for batch operations (auto remove / right-click batch), which will change many pair scenarios.
     * scrollMode is transparently transmitted to syncPairListSelectionNoLock - please use ScrollNever for batch operations,
     * Because then "jump to the next Pending" will decide whether to roll or not.
     */
    void finalizePairStateChange(DuplicatePairListView::ScrollMode scrollMode
                                     = DuplicatePairListView::ScrollAlways);
    /*
     * End of batch operation: If pair pointed to by m_currentIndex is no longer in Pending (it may have been jointly processed),
     * Just jump to the next Pending and refresh the main display area; after all processing, go to showNoMorePairs.
     * In this way, after batching remove, there is no need to "manually repeat the click again" to move forward.
     * The caller must already hold m_mutex and currentIndexMutex.
     */
    void advanceToNextPendingAfterBatch();
    /*
     * ===== Single pair action: wait for the disk to be loaded before moving forward =====
     *
     * Called after the action is submitted. If this pair generates a file operation (remove/ recovery is really enqueued),
     * Just point m_awaitFileOpPair to it and return true -- the caller [does] not need to return findNextPending.
     * There is no file operation (for example, this side has already been in duplicate, moveToDuplicate is directly accepted) and returns false,
     * The caller proceeds immediately according to the old process.
     */
    bool holdAdvanceUntilFileOpsSettle(const std::shared_ptr<PairInfo> &pair);
    /*
     * When the file operations of this pair are all settled and the user is still stuck on that pair, advance to the next Pending.
     * If the user has manually clicked away/closed the window, it will not be disturbed (only the mark will be cleared).
     * The lock is locked internally (m_mutex -> currentIndexMutex), and the caller should no longer hold the lock.
     */
    void advanceToNextPendingIfOn(const std::shared_ptr<PairInfo> &pair);
    /* Find the pair subscript (used for logs) that file belongs to, -1 means not found */
    int pairIndexOf(const std::shared_ptr<PairInfo> &pair) const;
    /* Find the pair subscript that "causes A/B of pair to become Invalid", -1 means not found */
    int findInvalidCausePair(int pairIndex, bool preferA);
    /*
     * Set some pair to a certain action in batches (the previous ones are processed first).
     * type is ActionRecord::None which means "revert to Pending".
     * Before processing each one, its current status will be rechecked (the previous processing may make it become Invalid or back to Pending).
     */
    void applyBatchAction(const QVector<int> &pairIndices, ActionRecord::Type type);
    /* Lazy loading of list thumbnails (only called in GUI thread, counted in the background) */
    void loadPairListThumbnails(const QVector<int> &pairIndices);

    QString pairRootFolder(int fileIdx) const;

    // alignment helper: returns aligned A & B (larger size) using INTER_LINEAR
    void makeAlignedPair(const cv::Mat &A, const cv::Mat &B, cv::Mat &outA, cv::Mat &outB) const;

    void fileUnloadMat(int fileIdx,int epoch);
    void fileLoadMat(int fileIdx,int epoch);

    /* Detailed session log file (temp dir); reset by openSessionLog at each new session. */
    QString m_sessionLogPath;
    QMutex  m_sessionLogMutex;
};

#endif // IMAGEDEDUPLICATEWINDOW_H
