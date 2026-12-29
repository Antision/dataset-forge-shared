#include "imagededuplicatewindow.h"
#include "deduppch.h"
#include "deduputils.h"
#include "dedupenv.h"
#include "foldercomparewidget.h"
#include "folderscope.h"   // Scope determination of directory level remove / jump (pure function, with single test)
#include "folderregionjump.h"   // Rules for jumping between directory comparison areas (pure function, with single test)
#include "paircandidates.h"  // Descriptor fingerprint: ORB Candidates are no longer rejected by hashing
#include "paircontextmenu.h" // Right-click menu for tiled columns (shared with list rows and operation buttons)
#include "animations.h"
#include "dupmove.h"
#include <QCryptographicHash>
#include <QDirIterator>

#include <QCloseEvent>   // closeEvent (import sorting: close window = execution plan)
#include <QDateTime>
#include <QDir>
#include <QStandardPaths>
#include <QThread>
#include <QWindow>
#include <QFile>
#include <QRegularExpression>
#include <QTime>
#include <QMutexLocker>

#include <cstdio>
#include <chrono>

using namespace std;
using namespace cv;

namespace {
/*
 * Panel line cleanup: drop the per-line "[yyyy-MM-dd HH:mm:ss]" wall-clock stamp
 * (the detailed file already has its own [HH:mm:ss.zzz][level] prefix) and the
 * "[auto] " marker, so the built-in log stays short and readable.
 */
QString sanitizePanelLogLine(QString line)
{
    static const QRegularExpression rxStamp(
        QStringLiteral("^\\[\\d{4}-\\d{2}-\\d{2} \\d{2}:\\d{2}:\\d{2}\\]\\s*"));
    line.remove(rxStamp);
    if (line.startsWith(QStringLiteral("[auto] ")))
        line.remove(0, 7);
    return line;
}
}   // namespace
using namespace dedup;

// small BK-tree for uint64_t with hammingDistance metric
struct BKNode {
    uint64_t val;
    std::vector<int> indices; // file indices that share this hash
    std::unordered_map<int, BKNode*> children; // distance -> child
    BKNode(uint64_t v, int idx) : val(v) { indices.push_back(idx); }
};

class BKTree {
public:
    BKTree() : root(nullptr) {}
    ~BKTree() { clear(root); }

    void insert(uint64_t val, int idx) {
        if (!root) { root = new BKNode(val, idx); return; }
        BKNode* cur = root;
        while (true) {
            int d = hammingDistance(cur->val, val);
            if (d == 0) {
                cur->indices.push_back(idx);
                return;
            }
            auto it = cur->children.find(d);
            if (it == cur->children.end()) {
                cur->children[d] = new BKNode(val, idx);
                return;
            } else {
                cur = it->second;
            }
        }
    }

    // find all indices whose value has hamming distance <= maxDist
    void query(uint64_t val, int maxDist, std::vector<int> &out) {
        queryRec(root, val, maxDist, out);
    }

private:
    BKNode* root;
    void queryRec(BKNode* node, uint64_t val, int maxDist, std::vector<int> &out) {
        if (!node) return;
        int d = hammingDistance(node->val, val);
        if (d <= maxDist) {
            out.insert(out.end(), node->indices.begin(), node->indices.end());
        }
        // children whose edge distance in [d - maxDist, d + maxDist]
        int lo = d - maxDist;
        int hi = d + maxDist;
        for (auto &kv : node->children) {
            int ed = kv.first;
            if (ed >= lo && ed <= hi) queryRec(kv.second, val, maxDist, out);
        }
    }

    void clear(BKNode* node) {
        if (!node) return;
        for (auto &kv : node->children) clear(kv.second);
        delete node;
    }
};

static inline QString nowStr() {
    return QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss");
}

/*
 * ============================ m_mutex Reentrancy Protection ============================
 * m_mutex is std::shared_mutex, the same thread recursively locks (even if all are shared locks)
 * Windows and SRWLock have undefined behavior and will directly deadlock. And here is a very deep call chain:
 *
 * displayPairByIndex (holds currentIndexMutex)
 *     -> displayPair
 * -> getDisplayCache / putDisplayCache (originally each wanted m_mutex)
 *     -> prefetchDisplayWindow
 * -> pruneDisplayCache (Originally I wanted to get m_mutex)
 *
 * These callers already hold m_mutex, and if they get it again, it will be self-locking.
 * The following uses "thread local mark" to record whether the current thread already holds m_mutex,
 * Let these internal functions skip repeated locking as needed (same effect as recursive lock RecursiveMutex).
 *
 * Note: This flag is only set/cleared in the "scope holding m_mutex",
 * The external semantics are not changed - callers that do not hold m_mutex will still lock normally.
 */
ImageDeduplicateWindow::MMutexScope::MMutexScope(int &depth) : m_depth(depth) { ++m_depth; }
ImageDeduplicateWindow::MMutexScope::~MMutexScope() { --m_depth; }


namespace {
thread_local int g_iwdMMutexDepth = 0;

inline bool iwdHoldsMMutex() { return g_iwdMMutexDepth > 0; }
}

/*
 * Usage: Put it at the front of the function body.
 * m_mutex is not held -> add shared lock normally;
 * Already held (same thread) -> Skip locking and only increase depth by 1 (use depth instead of bool to ensure correct nesting).
 * It is only used once in each function, so the variable name can be fixed.
 */
#define IWD_WITH_MMUTEX_SHARED()                                                  \
    std::shared_lock<std::shared_mutex> iwdSharedLk(m_mutex, std::defer_lock);    \
    if (!iwdHoldsMMutex()) iwdSharedLk.lock();                                    \
    ImageDeduplicateWindow::MMutexScope iwdMScope(g_iwdMMutexDepth)

/*
 * Format "quality gear". It is consistent with the logic of the same name in conflictwindow / datasetwindow.
 *
 * Only DQT estimates are used (and 101 in lossless format); detail area high-frequency zero coefficient ratios are pairwise relative values,
 * Single files are not comparable and therefore do not participate in scoring.
 */
static int qualityRank(const FileEntry& file) {
    QString fmtStr = file.format.toLower();
    if (fmtStr == "png") return 101;                 // Lossless
    if (fmtStr.startsWith("jp")&&(fmtStr.endsWith("g")||fmtStr.endsWith("e")))
        return file.quality;
    if (fmtStr == "gif") return 40;
    if (fmtStr == "bmp") return 101;
    if (fmtStr == "webp") {
        // Lossless webp is 101, lossy webp is 1..100 (obtained by webpquality parsing VP8 quantization index)
        // Only when parsing fails (corrupted/truncated/sequent frames of animation) will it fall into the neutral gear.
        if (file.quality < 0) return kUnknownQualityRank;
        return file.quality;
    }
    if (fmtStr == "heic") {
        // HEVC has no DQT; quality is a bits-per-pixel estimate (see estimateHeifQuality).
        if (file.quality < 0) return kUnknownQualityRank;
        return file.quality;
    }
    return 0;
}
// small helper to wrap a std::function into QRunnable
namespace {
/*
 * Uncaught exceptions in background tasks: Write to abort_trace.log (the same log as the crash scene) and never throw it out.
 *
 * QThreadPool will call qTerminate() when encountering an exception thrown by QRunnable::run() ->
 * std::terminate -> abort(), and std::set_terminate of MSVC only takes effect in the thread that calls it
 * (handler installed by main.cpp cannot manage the thread pool), and in the end you can only see "abort() has been called".
 * Here, exceptions and what() are first recorded at the task boundary.
 */
void recordTaskException(const char *where, const char *what)
{
    const QString ts = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));

    // User requirements: The log does not write to the C disk, unify M:/Temp/gallery_info
    const QString dir = ::dedupenv::logDir();
    if (!dir.isEmpty()) {
        const QString path = dir + QStringLiteral("/abort_trace.log");
        if (FILE *f = std::fopen(QDir::toNativeSeparators(path).toLocal8Bit().constData(), "a")) {
            std::fprintf(f, "\n[Task exception] %s | %s | thread=%llu | %s\n",
                         ts.toUtf8().constData(), where,
                         static_cast<unsigned long long>(
                             reinterpret_cast<quintptr>(QThread::currentThreadId())),
                         what ? what : "(null)");
            std::fclose(f);
        }
    }
    qDebug().noquote() << QStringLiteral("[Task exception] %1 | %2 | thread=%3")
                              .arg(QString::fromUtf8(where),
                                   QString::fromUtf8(what ? what : "(null)"))
                              .arg(reinterpret_cast<quintptr>(QThread::currentThreadId()));
}
} // namespace

class FunctionRunnable : public QRunnable {
public:
    FunctionRunnable(std::function<void()> fn) : m_fn(std::move(fn)) { setAutoDelete(true); }
    void run() override {
        /*
         * Exceptions in the task must not escape run():Qt. qTerminate() -> abort() will cause the entire process to die.
         * These tasks are caching/prefetching/pixel calculation. Failure once only affects yourself and will automatically retry next time.
         * (Actual measurement: auto remove After moving the file into duplicate/, the prefetch task follows the old path loadMat()
         * Unable to read the file, two threads were hit at the same time, each playing "abort() has been called")
         */
        try {
            m_fn();
        } catch (const std::exception &e) {
            recordTaskException("QRunnable", e.what());
        } catch (...) {
            recordTaskException("QRunnable", "non-std exception");
        }
    }
private:
    std::function<void()> m_fn;
};

/*
 * pixel diff Memory parameters of the task (used to limit the number of concurrent batch scans).
 *
 * Actual measurement (bench10, 32MP / 4626x7016 four channels PNG):
 * The instantaneous peak increment of a single task is ≈ 714MB, and after optimization ≈ 370MB.
 * These are normalizeToBGR / makeAlignedPair / computePixelDiff
 * The whole picture is newly allocated step by step (93MB one), not cached.
 * Each pixel is estimated as 12 bytes (3ch original image + 3ch original image + 3ch difference + 1ch grayscale, etc.).
 */
static const SIZE_T kPixelDiffBytesPerPixel   = 12;
static const SIZE_T kPixelDiffMemoryBudgetMB  = 1500;   // Instantaneous memory budget allowed for batch scans
/*
 * Concurrency limit.
 *
 * It cannot be opened based on the number of cores only: each task needs to decode 2 original images, and the matrix cache calculated by pix
 * (cachedFileIndices_forPixCompute) has fixed slots. worker The number exceeds the slot/2.
 * Eliminate each other and decode the same picture repeatedly - then adding threads will only be slower.
 * 16 slots -> up to 8 worker.
 */
static const size_t kPixDiffMaxWorkers = 8;
/*
 * How many times does a pair of graphs fail before setting pixel diff to 1 (sentinel) and stopping retrying.
 * Failure is usually caused by insufficient memory (allocation exception) or the file cannot be read temporarily. Give it a few chances first.
 * In order to avoid an accidental failure, this pair will be permanently marked as "100% difference".
 */
static const int kPixelDiffMaxFailures = 3;

/*
 * After the batch scan is completed, the maximum number of pairs that are "not counted" can be recalculated in a single thread.
 * The upper limit is to prevent extreme situations (such as the entire batch due to memory failure) from delaying the closing phase to dozens of minutes——
 * The excess will be calculated when the user switches to the corresponding picture.
 */
static const int kPixelDiffMaxSerialRetries = 60;

/*
 * The time budget for final calculation (milliseconds).
 *
 * Each pair of supplementary calculations must be re-decoded (about 1 second for a large image), and the limit based on the number of entries (60 pairs) is not enough:
 * 60 32MP pictures × 2 decoding may last several minutes, and the progress bar is already full, the user will feel
 * "Stuck at 99%/100%". The timeout part will not be cleared or discarded, and will be compensated when the user switches to that pair.
 */
static const qint64 kPixelDiffRepairBudgetMs = 20000;

ImageDeduplicateWindow::ImageDeduplicateWindow(QWidget *parent)
    : LiteWindow(parent)
{
    /*
     * .ui is installed into the content panel of LiteWindow (the one below the full-width title bar).
     *
     * The panel must first be renamed "ImageDeduplicateWindow":.ui. The rules for the side prompt color of A/B are:
     * QWidget#ImageDeduplicateWindow[abSide="A|B"], press objectName to select the window itself.
     * When setupUi(contentWidget()), the panel already has a name ("litewindowContent"),
     * uic will not be renamed, and that rule will never be matched - the panel will return to the default background color.
     */
    contentWidget()->setObjectName(QStringLiteral("ImageDeduplicateWindow"));
    ui.setupUi(contentWidget());
    /*
     * At the end of setupUi() of uic, "the incoming widget" will be called connectSlotsByName——
     * What is passed now is contentWidget(), and on_btn_xxx_clicked. These slots are all on the window class.
     * There is no one on the panel, so the automatic connections of all buttons are broken (the buttons can be pressed, but there is no response when clicked).
     * Make a correction here so that the automatic slot can be found on the real window object.
     */
    QMetaObject::connectSlotsByName(this);
    // in ctor after ui.setupUi(...)
    setFocusPolicy(Qt::StrongFocus);
    ::dedupenv::enableDarkTitleBar((void*)winId());// dark mode
    setWindowTitle(QStringLiteral("image deduplicate"));
    // The first display is sized according to sizeHint (.ui design size); after that, geometryKey remembers the user’s position.
    resize(1346, 781);

    /*
     * The close button of LiteWindow does not move closeEvent(hide + emit closed):
     * The session ending must be hung on closed(), otherwise when the user clicks X, "Execute plan/end this round"
     * None of this will happen. Re-show() the window when KeepOpen.
     */
    connect(this, &LiteWindow::closed, this, [this]() {
        if (m_closeSequenceDone) {       // closeEvent That road has ended
            m_closeSequenceDone = false;
            return;
        }
        if (!runCloseSequence()) {
            showAndRaise();
        }
    });

    m_pixelThreadPool = new QThreadPool(this);
    int ideal = QThread::idealThreadCount();
    int poolSize = std::max(1, std::min(4, ideal / 2));
    m_pixelThreadPool->setMaxThreadCount(poolSize);

    /*
     * Display graph prefetch dedicated thread pool.
     *
     * It must be the window's own pool: waitForDone() in the destructor can ensure that all prefetch tasks are exited before being dismantled.
     * member to prevent tasks from accessing m_files / m_mutex after the window is destroyed. Deliberately disagree with
     * m_pixelThreadPool Shared: Large image batches for pixel calculation will occupy the pool, and display image prefetching will follow
     * The screen will stay off the screen while queuing.
     */
    m_prefetchPool = new QThreadPool(this);
    m_prefetchPool->setMaxThreadCount(2);

    /*
     * Dedicated single-thread pool for file movement: remove/ recovery The physics of rename are executed serially here.
     * The reason for "single thread": the same file may be queued one after another [Moved to duplicate] -> [Restored] This kind of
     * Operations that are opposite to each other must be executed strictly in the order in which they are added to the queue to ensure that the final state is correct;
     * Multithreading in parallel will disrupt the order. Serialization also makes the handling of "move errors" a single point.
     */
    m_fileOpPool = new QThreadPool(this);
    m_fileOpPool->setMaxThreadCount(1);

    // m_display = findChild<DedupImageDisplayWidget*>("img_display_widget");
    m_display = ui.img_display_widget;
    if (!m_display) {
        qFatal("img_display_widget must be promoted to DedupImageDisplayWidget in Designer!");
    }

    // connect display signals
    connect(m_display, &DedupImageDisplayWidget::imagePainted, this, &ImageDeduplicateWindow::onDisplayImagePainted);
    connect(m_display, &DedupImageDisplayWidget::leftClicked, this, &ImageDeduplicateWindow::onDisplayLeftClicked);
    connect(m_display, &DedupImageDisplayWidget::rightClicked, this, &ImageDeduplicateWindow::onDisplayRightClicked);
    connect(m_display, &DedupImageDisplayWidget::toggleRequested, this, &ImageDeduplicateWindow::onDisplayRightClicked);
    connect(m_display, &DedupImageDisplayWidget::wheelScrolled,this,&ImageDeduplicateWindow::toggleAB);

    // worker
    m_worker = new DedupWorker(&m_dataEpoch,this);
    qRegisterMetaType<QVector<FileEntry>>("QVector<FileEntry>");
    connect(m_worker, &DedupWorker::scanProgress, this, &ImageDeduplicateWindow::onWorkerScanProgress);
    connect(m_worker, &DedupWorker::scanFinished, this, &ImageDeduplicateWindow::onWorkerScanFinished);
    connect(m_worker, &DedupWorker::logMessage, this, &ImageDeduplicateWindow::onWorkerLog);

    // default UI ranges
    ui.sb_pixdiff->setRange(0.0, 1.0);
    ui.sb_pixdiff->setSingleStep(0.0001);
    ui.sb_pixdiff->setValue(m_pixdiffThreshold);
    ui.sb_area->setRange(0.0, 1.0);
    ui.sb_area->setSingleStep(0.0001);
    ui.sb_area->setValue(m_areaThreshold);

    // if (!ui.info_widget->layout()) ui.info_widget->setLayout(new QVBoxLayout(ui.info_widget));

    connect(ui.btn_clear, &QPushButton::clicked, this, &ImageDeduplicateWindow::on_btn_clear_clicked);

    ui.lb_path_a->installEventFilter(this);
    ui.lb_path_b->installEventFilter(this);
    /*
     * Qt6's windowsvista style, QPlainTextEdit's own stylesheet(.ui)
     * `background-color: rgb(18,15,25)`) only affects the outer frame, and viewport is used to draw text.
     * The internal independent QWidget does not eat the parent control stylesheet / palette - the result is the log box
     * A white background with white characters. Actual measurement (see build/_probe_logbg.cpp): Only connect stylesheet directly
     * Set it to viewport(), and the text area will actually become darker.
     */
    if (ui.pte_log) {
        auto *vp = ui.pte_log->viewport();
        vp->setStyleSheet(QStringLiteral(
            "QWidget { background-color: rgb(18, 15, 25); color: rgb(255, 255, 255); }"));
    }
    /* Filter for large picture control: Navigation keys (Ctrl+A / ← / →) must have nothing to do with focus, see handleNavigationShortcut */
    if (m_display) m_display->installEventFilter(this);
    /*
     * Application-level filter: in filter mode Tab must exit the filter no matter
     * which child has focus. Widgets intercept Tab for focus traversal before
     * their keyPressEvent runs, so a window key handler alone can never see it.
     * The handler only acts while m_filter.active and the receiver belongs to
     * this window (see eventFilter).
     */
    if (QCoreApplication *app = QCoreApplication::instance())
        app->installEventFilter(this);

    // The right-click menu of the operation button (each button only gives its own range variant), the left-click semantics remain unchanged
    setupActionButtonContextMenus();
    /*
     * Button tooltip only writes one copy in setupActionButtonContextMenus (including left-click semantics,
     * Right-click entry and shortcut keys) to avoid inconsistency between the two copywritings.
     */

    // ===== Picture pair list (DuplicatePairListView) =====
    m_pairList = ui.pair_list_view;
    if (m_pairList) {
        /*
         * The list also has the navigation key filter: if not, "focus on the list and press →" will be QListView
         * The built-in navigation is eaten, and large pictures do not turn pages (see handleNavigationShortcut).
         */
        m_pairList->installEventFilter(this);
        connect(m_pairList, &DuplicatePairListView::pairActivated,
                this, &ImageDeduplicateWindow::onPairActivated);
        connect(m_pairList, &DuplicatePairListView::invalidPairActivated,
                this, &ImageDeduplicateWindow::onInvalidPairActivated);
        // Lazy loading with the QueuedConnection: list may register visible rows while holding m_mutex,
        // For queued execution, you can wait for the lock to be released before reading m_pairs to avoid self-locking.
        static const int kVecIntType = qRegisterMetaType<QVector<int>>("QVector<int>");
        Q_UNUSED(kVecIntType);
        connect(m_pairList, &DuplicatePairListView::lazyLoadRequested,
                this, &ImageDeduplicateWindow::onPairListLazyLoad,
                Qt::QueuedConnection);
        connect(m_pairList, &DuplicatePairListView::contextMenuRequested,
                this, &ImageDeduplicateWindow::onPairListContextMenuRequested);
    } else {
        qWarning() << "imagededuplicatewindow.ui: pair_list_view must be promoted to "
                      "DuplicatePairListView!";
    }

    ui.splitter->setSizes({800, 200,200});
    ui.splitter->setStretchFactor(0, 2);
    ui.splitter->setStretchFactor(1, 0);
    ui.splitter->setStretchFactor(2, 1);

    /*
     * The width of the right information panel must be determined only by splitter and cannot be carried away by the label text inside.
     *
     * Phenomenon: When cutting pictures/cutting pair, the img_display_widget in the middle will become wider and narrower.
     * Reason: lb_path_a / lb_path_b displays the complete file path, and wordWrap is turned on;
     * There are no spaces in the path. QTextLayout thinks that "one word" is as wide as the entire path, so
     * minimumSizeHint width of QLabel = path pixel width. QSplitter The panel cannot be pressed to
     * Below the minimum width, you can only squeeze the middle column - re-layout every time a pair of pictures is changed.
     *
     * Set the horizontal size policy to Ignored: layout and no longer use the width of the label as a constraint.
     * The label gets the width given to it by the column, and the text is wrapped inside (the path is broken by characters).
     */
    for (QLabel *lb : {ui.lb_path_a, ui.lb_path_b}) {
        if (!lb) continue;
        lb->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        lb->setMinimumWidth(0);
    }
    // Leave a lower limit for the sidebar itself to prevent it from being dragged until there are only a few pixels left and the content cannot be seen.
    if (ui.sideWidget)
        ui.sideWidget->setMinimumWidth(160);

    std::unique_lock<std::shared_mutex> lk(m_mutex);
    clearState();

    /* Task queue button: initially empty -> "No pending tasks" + disabled */
    updateSessionQueueUi();
}

ImageDeduplicateWindow::~ImageDeduplicateWindow()
{
    /*
     * No new backend dispatches will be accepted from here on.
     * Although events will not be processed during destruction, the closing logic (restoreFromDuplicate, etc.) is theoretically possible
     * Go to displayPairByIndex -> prepareDisplayPairAsync; then the task will be in
     * Enter the pool "after waitForDone", and then touch the m_files that is being destroyed.
     */
    m_tearingDown.store(true);

    /*
     * The window is destroyed before the import and sorting session ends (typical: the user exits the program directly without clicking X to close the window).
     * At this time, the time to "close the window and execute the plan" will never come - make it clear to avoid users thinking that
     * The arrangement has taken effect. [Don't] make your own decisions here to perform supplementary execution: the log window may have been destroyed first.
     * Moreover, it is inappropriate to touch the user's files without the user's confirmation.
     */
    if (m_importSessionActive) {
        qWarning() << "ImageDeduplicateWindow: The import sorting session has not ended and the window has been destroyed;"
                      "This consolidation plan will not be executed (the file has not been modified)";
        m_importSessionActive = false;
    }

    if (m_worker) m_worker->cancel();

    /*
     * Deduplication and finishing (4.2): When exiting the program directly without clicking X on the window, closeEvent will not come ——
     * Add the ending of the same caliber here to avoid "closing the window counts as the end, but exiting the program does not count".
     * m_autoDupFinalized guarantees and closeEvent will only do it once when triggered repeatedly;
     * The relocated/removed rename is added to the queue before the following waitForDone(), and the placement is guaranteed by that wait.
     */
    {
        std::shared_lock<std::shared_mutex> lk(m_mutex);
        MMutexScope mScope(g_iwdMMutexDepth);
        std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
        finalizeExactDuplicateOwnership(/*uiRefresh=*/false);
    }

    if (m_pixelThreadPool) {
        m_pixelThreadPool->waitForDone();
    }
    /*
     * Display image prefetch: You must wait for it to finish running before disassembling m_files.
     * This pool belongs to the window itself (not the global pool), so waitForDone is meaningful;
     * It doesn’t matter the order after the pixel pool, but it must be before fileOpPool below——
     * Prefetching read-only files will not wait for each other in the move queue.
     */
    if (m_prefetchPool) {
        /*
         * Record the number of prefetches still flying when the window is closed; normally it should be waited in place by waitForDone().
         */
        {
            std::lock_guard<std::mutex> lk(m_displayCacheMutex);
            if (!m_displayPrefetchInFlight.isEmpty()) {
                qDebug() << "[~ImageDeduplicateWindow] still exists during destruction"
                         << m_displayPrefetchInFlight.size()
                         << "Display image prefetch tasks, wait for them to exit";
            }
        }
        m_prefetchPool->waitForDone();
    }
    /*
     * Wait for the file movement queue to run out before exiting.
     * Not just "elegant": before rename in the queue has been executed, UI has been optimistically updated with FileEntry,
     * Exiting directly will make "the interface shows moved to duplicate" inconsistent with the actual status of the disk -
     * This is the user's file and must be moved to a consistent state.
     * The queue is single-threaded and serial, and waitForDone will wait for it to complete the remaining operations.
     */
    if (m_fileOpPool) {
        m_fileOpPool->waitForDone();
    }
}
void ImageDeduplicateWindow::showAndRaise()
{
    liteShowWindow(this, true);
}

void ImageDeduplicateWindow::setEnablePixelDiff(bool enable) {
    m_enablePixelDiff.store(enable);
    // Optional: When closing pixel diff, clear the queue to be calculated to release memory/cancel work
    if (!enable) {
        // Do not actively change m_pairs[].pixelRatioComputed to avoid changing the semantics of UI; but clear the queue list
        std::lock_guard<std::mutex> queue_mtx(m_pixelQueuedMutex);
        m_pixelQueued.clear();
    }
}

void ImageDeduplicateWindow::keyPressEvent(QKeyEvent *event)
{
    /*
     * ===== Global navigation keys: processed before all business keys =====
     *
     * Ctrl+A -> Select all rows in the list on the right
     * ← / → -> Previous pair / Next pair (always affects the big picture in the middle)
     * Shift+← / Shift+→ -> Previous/next directory comparison area
     *
     * The placement points of these three groups of keys have nothing to do with focus: the focus may be on an operation button, on a picture control,
     * Might as well be on the list. The user's mental model is "Ctrl+A" which always selects all in the right list.
     * The left and right keys will always "enlarge the picture", and it should not be invalid just because of which control was clicked.
     */
    if (handleNavigationShortcut(event))
        return;

    /*
     * The business keys only recognize [Pure Key] and [Pure Shift].
     *
     * The judgment must be strict here, not just "whether there is Shift": Ctrl+A (when the focus is on the window or button
     * bubble up here) will be regarded as remove B. The user wants to select all but deletes one picture. Same goes for Ctrl+S / Ctrl+D.
     */
    const Qt::KeyboardModifiers mods = event->modifiers() & ~Qt::KeypadModifier;
    const bool shift = (mods == Qt::ShiftModifier);
    const bool plain = (mods == Qt::NoModifier);

    /*
     * Tab in filter state = exit the filter (same as the "finished" button).
     * Must be handled here: the default Tab behavior is focus traversal and never
     * leaves the filter; focus may also sit on the list/picture/log (their event
     * filters forward this key too, see eventFilter).
     */
    if (event->key() == Qt::Key_Tab && mods == Qt::NoModifier) {
        if (m_filter.active) {
            finishSimilarityFilter();
            event->accept();
            return;
        }
        QWidget::keyPressEvent(event);
        return;
    }

    /*
     * Shift + a/s/d = Use the current pair as the anchor point to enter the filter (see startFilterFromCurrentPair):
     * Shift+A -> filter B (the anchor point is the picture B)
     * Shift+S -> filter both (A, B are all anchor points)
     * Shift+D -> filter A (the anchor point is the picture A)
     * Corresponds to a/s/d (remove B / remove both / remove A), just enter the screening first.
     *
     * In filter state the keys mean something different (see filterPairAction):
     * a / s = remove the other side; d = undo the "remove other side" of the
     * current row (restore the deleted pair) and keep filtering - d must NOT exit
     * the filter (exit is Tab / finished).
     */
    if (event->key() == Qt::Key_Space && plain)
    {
        on_btn_jmp_clicked();
    }
    else if (event->key() == Qt::Key_A)
    {
        if (shift)      startFilterFromCurrentPair(FilterEntryMode::FilterFromB);
        else if (plain) on_btn_rm_b_clicked();
    }
    else if (event->key() == Qt::Key_D)
    {
        if (shift)      startFilterFromCurrentPair(FilterEntryMode::FilterFromA);
        else if (plain) {
            if (m_filter.active) filterRestoreRemovedB();
            else                 on_btn_rm_a_clicked();
        }
    }
    else if (event->key() == Qt::Key_S)
    {
        if (shift)      startFilterFromCurrentPair(FilterEntryMode::FilterFromBoth);
        else if (plain) on_btn_rm_both_clicked();
    }
    else if (event->key() == Qt::Key_Q && plain)
    {
        // Q: maintains the original semantics (directory mode jumps to these two directories, normal mode jumps to the pair containing the current picture)
        on_btn_jump_this_file_clicked();
    }
    /*
     * Shift + Backspace: restores the selected row to Pending.
     *
     * The list is ExtendedSelection, so there is no need to specialize in multiple selections: select one row to restore one row, and select multiple rows to restore in batches.
     * The prompt sound is played by applyBatchAction according to "how many rows are actually processed" (single row pop / multi-row bubble),
     * There is no sound when all are skipped - that means the idea has not been implemented, and "success" feedback should not be given.
     */
    else if (event->key() == Qt::Key_Backspace && shift)
    {
        QVector<int> rows;
        if (m_pairList)
            rows = m_pairList->selectedPairIndices();
        if (rows.isEmpty() && m_currentIndex >= 0)
            rows.push_back(m_currentIndex);
        if (rows.isEmpty())
            return;
        onPairListBatchAction(rows, static_cast<int>(PairBatchAction::SetPending));
    }
    else
    {
        QWidget::keyPressEvent(event); // Keep default behavior
    }
}

bool ImageDeduplicateWindow::handleNavigationShortcut(QKeyEvent *ke)
{
    if (!ke || ke->type() != QEvent::KeyPress)
        return false;

    const Qt::KeyboardModifiers mods = ke->modifiers() & ~Qt::KeypadModifier;

    if (ke->key() == Qt::Key_A && mods == Qt::ControlModifier) {
        selectAllPairsInList();
        return true;
    }

    /*
     * ←/→ Only recognize pure buttons. Shift+←/→ is a directory area jump.
     *
     * When the focus is in the list, QListView will originally use these two keys as internal navigation (the left and right keys in IconMode
     * Move the selected item, which is meaningless under ListMode but is still consumed), and when the focus is on the image control/button, it depends on
     * Events have to bubble up to get to the window - neither path is stable. The unified judgment is here, and the list/picture control is used
     * The event filter sends these two keys in (see eventFilter), so "pressing the right button must be the next pair".
     */
    if (ke->key() == Qt::Key_Right) {
        if (mods == Qt::NoModifier)    { goToNextPair(); return true; }
        if (mods == Qt::ShiftModifier) { goToNextFolderRegionPair(); return true; }
        return false;
    }
    if (ke->key() == Qt::Key_Left) {
        if (mods == Qt::NoModifier)    { goToPreviousPair(); return true; }
        if (mods == Qt::ShiftModifier) { goToLastFolderRegionPair(); return true; }
        return false;
    }
    return false;
}

void ImageDeduplicateWindow::selectAllPairsInList()
{
    /*
     * Ctrl+A: selects all rows in the pair list on the right.
     *
     * Why not let QListView handle it on its own: that requires focus to be exactly on the list. The actual process of the user is
     * "Shift+S enter filter -> Ctrl+A select all filtered pairs -> s/a batch remove", the center focus often stops at
     * On the button or large picture just clicked, Ctrl+A cannot be found in the list. Instead, it bubbles up to the window and is regarded as remove B.
     *
     * In the filtering state, there are only the selected pairs in the list, so "select all" naturally means "select all filtered results".
     * No additional distinction is needed.
     */
    if (!m_pairList || !m_pairList->model())
        return;

    const int rows = m_pairList->model()->rowCount();
    if (rows <= 0) {
        createFloatingLabel(this, QStringLiteral("There are no available pairs in the list"));
        return;
    }

    m_pairList->selectAll();
    /*
     * selectAll() only changes the selection set, leaving currentIndex unchanged - this is exactly what you want:
     * The big picture still shows the current pair. When pressing s/a, dispatchPairAction will see "Multiple Selection"
     * Thus taking the batch route.
     */
    logDetail(QStringLiteral("[%1] Ctrl+A: Select list all %2 Row %3")
                .arg(nowStr()).arg(rows)
                .arg(m_filter.active ? QStringLiteral("(filter results)") : QString()));
}

void ImageDeduplicateWindow::closeEvent(QCloseEvent *ev)
{
    if (m_closeSequenceDone) {
        ev->accept();
        return;
    }
    if (!runCloseSequence()) {
        ev->ignore();
        return;
    }
    m_closeSequenceDone = true;
    // After accept LiteWindow::closeEvent will be sent again closed() - see it over there
    // m_closeSequenceDone will return directly and will not run the ending twice.
    LiteWindow::closeEvent(ev);
}

bool ImageDeduplicateWindow::runCloseSequence()
{
    /*
     * ===== Close the window = This session is over: Let the batch pix diff stop immediately =====
     *
     * clear The rhythm of file is "Close the window -> Immediately move the pictures determined to be duplicates into the Recycle Bin -> Next folder".
     * The batch phase of pix diff is the detached thread + its own worker, which is judged by m_dataEpoch
     * Is it obsolete? Push epoch when the window is closed, worker is flying, return to the top of core, return immediately, queued ones
     * All tasks are invalidated to avoid continuing to read the files in m_files that will be deleted. When windows are reused load()
     * It will be +1 again and will not affect the next round.
     */
    auto stopPixelDiffPhase = [this]() {
        m_dataEpoch.fetch_add(1, std::memory_order_relaxed);
        std::unique_lock<std::mutex> lkQ(m_queue.mtx);
        std::queue<std::shared_ptr<PairInfo>>().swap(m_queue.q);
    };

    /*
     * This round of tasks ends here: mark idle + start the next round of event loop at the head of the queue.
     *
     * Must be postponed to the next round: this is still inside closeEvent, immediately following
     * QWidget::closeEvent() will drop the window hide; if you show() the next task now
     * The window will be covered by hide this time (clear file continueAfterWindow
     * Use QTimer::singleShot(0) for the same reason).
     */
    auto finishSessionAndPump = [this]() {
        m_sessionActive = false;
        m_currentSessionLabel.clear();
        updateSessionQueueUi();
        QTimer::singleShot(0, this, [this]() { pumpSessionQueue(); });
    };

    /*
     * The directory comparison window is an independent top-level window: if you don't close it, the program will not exit even if the main window is closed.
     * (Qt defaults to quitOnLastWindowClosed and the window is still alive).
     * Destroy it directly here without triggering closedByUser - you should not create image pairs or start threads while closing the window.
     */
    if (m_folderCompareWidget) {
        FolderCompareWidget *w = m_folderCompareWidget;
        m_folderCompareWidget = nullptr;
        w->blockSignals(true);
        w->close();
        w->deleteLater();
    }

    /*
     * Import finishing mode: Close = "This session is over and the plan can be executed."
     * Let the session ask first (it needs to distinguish between "execute sorting / continue comparison / abandon this sorting"),
     * If it is rejected, it will remain in the window - note that the closing should be placed after this confirmation. Canceling the window should not close the account.
     */
    if (m_importSessionActive && m_importCloseHandler) {
        switch (m_importCloseHandler()) {
        case ImportCloseResult::KeepOpen:
            return false;

        case ImportCloseResult::AbortSession:
            /*
             * Give up: None of the session's plans are executed, and the window itself is closed as usual.
             *
             * Here [cannot] go to the following importSessionClosed - the meaning of that signal is
             * "The user is done, go and execute the plan." Therefore, we must first reset all session-related states.
             * Then send importSessionAborted separately to let the session discard m_data.
             *
             * Neither do finalizeExactDuplicateOwnership: import sorting is Deferred mode,
             * This function is originally idling here (m_exactDupMoves is empty), but the semantics of "giving up"
             * It is required not to touch even the final entrance that says "the disk may be moved".
             */
            stopPixelDiffPhase();
            m_importSessionActive = false;
            m_importCloseHandler = nullptr;
            m_fileOpMode = FileOpMode::Immediate;
            emit importSessionAborted();
            emit windowClosed();
            finishSessionAndPump();
            return true;

        case ImportCloseResult::Execute:
            break;
        }
    }

    /*
     * End of deduplication (4.2): Window closed = This round of deduplication ends here.
     *
     * This is one of the criteria for judging "duplication completion" (the other is to enter the next round, see clearState()),
     * Deliberately not based on "all pair have been processed": that only means that there is currently no Pending in the list.
     * The user can simply close the window without any further processing - the remaining Pending will not be included in the statistics, but the finishing touches must be followed.
     * It is consistent with the judgment of deduplicate_import.
     *
     * The end needs to read m_pairs / m_files that are still alive, so it must be before any cleanup; fetching/removing is
     * For queued serial execution, the earlier you join the queue, the more likely it is that it will actually fall on the disk after closing the window.
     * The uiRefresh=false: list will no longer exist immediately and does not need to be rebuilt.
     */
    {
        std::shared_lock<std::shared_mutex> lk(m_mutex);
        MMutexScope mScope(g_iwdMMutexDepth);
        std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
        finalizeExactDuplicateOwnership(/*uiRefresh=*/false);
    }

    /* The ending has been calculated based on this round of data - now you can stop the pix diff in the background */
    stopPixelDiffPhase();

    /*
     * Ordinary deduplication mode: close means close, without any file operations.
     */
    if (!m_importSessionActive) {
        emit windowClosed();
        finishSessionAndPump();
        return true;
    }

    /*
     * Drop the mark first and then send the signal: the session in the signal slot will immediately read importPairResults() and start execution.
     * If close is received again during this period, a session will not be opened again.
     */
    m_importSessionActive = false;
    emit importSessionClosed();
    emit windowClosed();
    finishSessionAndPump();
    return true;
}

QVector<ImageDeduplicateWindow::ImportPairResult> ImageDeduplicateWindow::importPairResults()
{
    QVector<ImportPairResult> out;

    std::shared_lock<std::shared_mutex> lk(m_mutex);
    out.reserve(static_cast<int>(m_pairs.size()));
    for (const std::shared_ptr<PairInfo> &p : m_pairs) {
        if (!p) continue;

        ImportPairResult r;
        std::lock_guard<std::mutex> lkState(p->stateMutex);
        if (p->idxA >= 0 && p->idxA < (int)m_files.size())
            r.pathA = m_files[p->idxA].currentPath;
        if (p->idxB >= 0 && p->idxB < (int)m_files.size())
            r.pathB = m_files[p->idxB].currentPath;
        r.state = static_cast<int>(p->state);
        r.decisionSeq = p->decisionSeq;
        r.removedMask = int(p->removedMask);
        out.push_back(r);
    }
    return out;
}

/* ==================================================================
 * remove cover: explicit A/B pair session (Deferred)
 * ================================================================== */
/* ==================================================================
 * Task queue: scheduling when four types of sessions share the same window object
 * ================================================================== */

void ImageDeduplicateWindow::enqueueSession(const QString &label,
                                            std::function<void()> start)
{
    if (!start) return;

    m_sessionQueue.enqueue(SessionRequest{label, std::move(start)});
    updateSessionQueueUi();

    /*
     * Idle: Start immediately. Busy: Queued, closeEvent will set m_sessionActive to false
     * And in the next round of event loop, pump is the head of the team.
     *
     * This cannot be unconditional. pump:The current task may be inside closeEvent (clear file
     * The consumer will queue up the next folder again in the slot), and the window has not really been closed at that time.
     */
    if (!m_sessionActive)
        pumpSessionQueue();
}

void ImageDeduplicateWindow::pumpSessionQueue()
{
    if (m_sessionActive) {
        updateSessionQueueUi();
        return;
    }
    if (m_sessionQueue.isEmpty()) {
        m_currentSessionLabel.clear();
        updateSessionQueueUi();
        return;
    }

    const SessionRequest req = m_sessionQueue.dequeue();
    m_sessionActive = true;
    m_currentSessionLabel = req.label;
    updateSessionQueueUi();

    /*
     * req.start contains load* (with m_mutex exclusive lock internally) and show windows.
     * This function does not hold a lock and is safe to call directly.
     *
     * start may also accomplish nothing: the directory does not exist, the scan entry throws an exception, or the window is at start
     * The inside is turned off. If not processed, m_sessionActive will always be true, the queue is empty but the button is still
     * It says "end current task", and the external session will also keep waiting for the window closing signal that will not come. here at start
     * When thrown, restore the "busy" mark and jump to the next task.
     */
    try {
        req.start();
    } catch (const std::exception &e) {
        qWarning() << "[session queue] start failed:" << e.what();
        logLine(QStringLiteral("Task startup failed (%1), skipped: %2")
                    .arg(QString::fromUtf8(e.what()), req.label));
        m_sessionActive = false;
        m_currentSessionLabel.clear();
        updateSessionQueueUi();
        QTimer::singleShot(0, this, [this]() { pumpSessionQueue(); });
    } catch (...) {
        qWarning() << "[session queue] start failed with unknown exception";
        logLine(QStringLiteral("Task startup failed (unknown exception), skipped: %1").arg(req.label));
        m_sessionActive = false;
        m_currentSessionLabel.clear();
        updateSessionQueueUi();
        QTimer::singleShot(0, this, [this]() { pumpSessionQueue(); });
    }
}

void ImageDeduplicateWindow::updateSessionQueueUi()
{
    if (!ui.btn_next_task) return;

    const int queued = m_sessionQueue.size();

    if (!m_sessionActive && queued == 0) {
        ui.btn_next_task->setText(QStringLiteral("No pending tasks"));
        ui.btn_next_task->setToolTip(QString());
        ui.btn_next_task->setEnabled(false);
        return;
    }

    QString text;
    if (m_sessionActive) {
        text = queued > 0
                   ? QStringLiteral("End current task · Queue %1").arg(queued)
                   : QStringLiteral("End current task");
    } else {
        text = QStringLiteral("Start next task (%1)").arg(queued);
    }

    /*
     * The button is very narrow in the lower right corner, and the long task name will overwhelm it - elide is truncated, and the complete content is in tooltip.
     */
    const QFontMetrics fm(ui.btn_next_task->font());
    const int avail = qMax(60, ui.btn_next_task->width() - 12);
    ui.btn_next_task->setText(fm.elidedText(text, Qt::ElideRight, avail));

    QString tip;
    if (!m_currentSessionLabel.isEmpty())
        tip = QStringLiteral("Current: %1").arg(m_currentSessionLabel);
    if (queued > 0)
        tip += (tip.isEmpty() ? QString() : QStringLiteral("\n"))
               + QStringLiteral("There are %1 tasks in the queue").arg(queued);
    ui.btn_next_task->setToolTip(tip);
    ui.btn_next_task->setEnabled(true);
}

void ImageDeduplicateWindow::on_btn_next_task_clicked()
{
    if (m_sessionActive) {
        /*
         * End the current task = close the window: closeEvent adopts the submission semantics (clear file).
         * There it is handed over to the session for execution), and then in the next round of event loop pump is the head of the queue.
         * If the current session's closeHandler selects "Continue Comparison" (KeepOpen), close()
         * Will be ignored and queued - that's the user's choice.
         */
        close();
        return;
    }
    pumpSessionQueue();
}

void ImageDeduplicateWindow::loadPairSession(const QVector<QPair<QString, QString>> &pairs)
{
    loadPairSessionWithStates(pairs, {});
}

bool ImageDeduplicateWindow::hasPairBatch(const QVector<QPair<QString, QString>> &pairs)
{
    if (pairs.isEmpty() || m_explicitPairs.size() != pairs.size())
        return false;
    auto norm = [](const QString &path) {
        return QDir::cleanPath(QDir::fromNativeSeparators(path)).toLower();
    };
    QSet<QString> loaded;
    loaded.reserve(m_explicitPairs.size());
    for (const auto &pair : std::as_const(m_explicitPairs))
        loaded.insert(norm(pair.first) + QLatin1Char('\n') + norm(pair.second));
    for (const auto &pair : pairs) {
        const QString key = norm(pair.first) + QLatin1Char('\n') + norm(pair.second);
        if (!loaded.contains(key))
            return false;
    }
    return true;
}

void ImageDeduplicateWindow::applyPairStates(const QVector<PairInitialState> &states)
{
    if (states.isEmpty())
        return;
    auto norm = [](const QString &path) {
        return QDir::cleanPath(QDir::fromNativeSeparators(path)).toLower();
    };
    QHash<QString, PairInitialState> byPair;
    byPair.reserve(states.size());
    for (const PairInitialState &state : states)
        byPair.insert(norm(state.pathA) + QLatin1Char('\n') + norm(state.pathB), state);

    std::unique_lock<std::shared_mutex> lk(m_mutex);
    MMutexScope mScope(g_iwdMMutexDepth);   // refreshPairListRow must not re-lock
    for (int i = 0; i < int(m_pairs.size()); ++i) {
        const std::shared_ptr<PairInfo> &pair = m_pairs[i];
        if (!pair || pair->idxA < 0 || pair->idxA >= int(m_files.size())
            || pair->idxB < 0 || pair->idxB >= int(m_files.size()))
            continue;
        const QString key = norm(m_files[pair->idxA].currentPath)
                            + QLatin1Char('\n') + norm(m_files[pair->idxB].currentPath);
        const auto hit = byPair.constFind(key);
        if (hit == byPair.constEnd())
            continue;
        {
            std::lock_guard<std::mutex> lkState(pair->stateMutex);
            pair->state = PairState(hit->state);
            pair->removedMask = quint8(hit->removedMask);
            pair->invalidMask = 0;
            ++pair->decisionSeq;
        }
        refreshPairListRow(i);   // has its own m_mutex guard
    }
}

bool ImageDeduplicateWindow::isPairSuperset(const QVector<QPair<QString, QString>> &pairs)
{
    if (pairs.isEmpty() || m_explicitPairs.isEmpty())
        return false;
    auto norm = [](const QString &path) {
        return QDir::cleanPath(QDir::fromNativeSeparators(path)).toLower();
    };
    QSet<QString> loaded;
    loaded.reserve(m_explicitPairs.size());
    for (const auto &pair : std::as_const(m_explicitPairs))
        loaded.insert(norm(pair.first) + QLatin1Char('\n') + norm(pair.second));
    QSet<QString> next;
    next.reserve(pairs.size());
    for (const auto &pair : pairs)
        next.insert(norm(pair.first) + QLatin1Char('\n') + norm(pair.second));
    if (next.size() <= loaded.size())
        return false;
    for (const QString &key : loaded)
        if (!next.contains(key))
            return false;
    return true;
}

bool ImageDeduplicateWindow::scanNewFilesSync(const QStringList &paths, QVector<FileEntry> *out)
{
    if (paths.isEmpty()) {
        if (out) out->clear();
        return true;
    }
    std::atomic<int> epoch{1};
    DedupWorker worker(&epoch);
    worker.setCacheEnabled(true);
    QEventLoop loop;
    bool finished = false;
    QObject::connect(&worker, &DedupWorker::scanFinished, &loop,
                     [&](QVector<FileEntry> files, int) {
                         if (out) *out = std::move(files);
                         finished = true;
                         loop.quit();
                     });
    QObject::connect(&worker, &DedupWorker::logMessage, &loop,
                     [](const QString &) {});
    QTimer::singleShot(60000, &loop, &QEventLoop::quit);
    worker.startScanFiles(paths, 1);
    loop.exec();
    worker.cancel();
    return finished;
}

bool ImageDeduplicateWindow::appendPairsIncremental(
    const QVector<QPair<QString, QString>> &pairs,
    const QVector<PairInitialState> &states)
{
    auto norm = [](const QString &path) {
        return QDir::cleanPath(QDir::fromNativeSeparators(path)).toLower();
    };

    QSet<QString> known;
    for (const FileEntry &file : std::as_const(m_files))
        known.insert(norm(file.currentPath));

    QStringList newPaths;
    for (const auto &pair : pairs) {
        for (const QString &path : {pair.first, pair.second}) {
            if (!path.isEmpty() && !known.contains(norm(path))) {
                known.insert(norm(path));
                newPaths.append(path);
            }
        }
    }

    QVector<FileEntry> scanned;
    // A handful of new files: scan them synchronously and append. A large batch
    // is better handled by the normal asynchronous reload (progress UI, no
    // frozen window); the pixel-diff cache still avoids recomputing old pairs.
    if (newPaths.size() > 50)
        return false;
    if (!newPaths.isEmpty() && !scanNewFilesSync(newPaths, &scanned)) {
        logDetail(QStringLiteral("[%1] Incremental pair update: scanning the new files failed")
                    .arg(nowStr()), true);
        return false;
    }

    QHash<QString, PairInitialState> stateByPair;
    stateByPair.reserve(states.size());
    for (const PairInitialState &state : std::as_const(states))
        stateByPair.insert(norm(state.pathA) + QLatin1Char('\n') + norm(state.pathB), state);

    std::unique_lock<std::shared_mutex> lk(m_mutex);
    for (FileEntry &entry : scanned) {
        if (entry.originalPath.isEmpty()) entry.originalPath = entry.currentPath;
        m_files.push_back(std::move(entry));
    }

    QHash<QString, int> indexByPath;
    indexByPath.reserve(m_files.size());
    for (int i = 0; i < int(m_files.size()); ++i)
        indexByPath.insert(norm(m_files[i].currentPath), i);

    QSet<QString> existing;
    existing.reserve(m_pairs.size());
    for (const auto &pair : std::as_const(m_pairs)) {
        if (!pair || pair->idxA < 0 || pair->idxB < 0)
            continue;
        existing.insert(QString::number(pair->idxA) + QLatin1Char('\n')
                        + QString::number(pair->idxB));
    }

    int added = 0;
    for (const auto &pr : pairs) {
        const int a = indexByPath.value(norm(pr.first), -1);
        const int b = indexByPath.value(norm(pr.second), -1);
        if (a < 0 || b < 0 || a == b)
            continue;
        const QString key = QString::number(a) + QLatin1Char('\n') + QString::number(b);
        if (existing.contains(key))
            continue;
        existing.insert(key);

        const FileEntry &fa = m_files[a];
        const FileEntry &fb = m_files[b];
        auto pi = std::make_shared<PairInfo>();
        pi->idxA = a;
        pi->idxB = b;
        const auto stateHit = stateByPair.constFind(
            norm(pr.first) + QLatin1Char('\n') + norm(pr.second));
        if (stateHit != stateByPair.constEnd()) {
            pi->state = PairState(stateHit->state);
            pi->removedMask = quint8(stateHit->removedMask);
        }
        pi->pHashDistance = dedup::hammingDistance(fa.pHash, fb.pHash);
        pi->dHashDistance = dedup::hammingDistance(fa.dHash, fb.dHash);
        if (!fa.orbDescriptors.empty() && !fb.orbDescriptors.empty()) {
            const dedup::OrbVerifyResult result = dedup::verifyOrbPair(
                fa.orbDescriptors, fa.orbPoints, fb.orbDescriptors, fb.orbPoints);
            pi->orbMatchRatio = result.inlierRatio;
            pi->orbInliers = result.inliers;
        }
        m_pairs.push_back(pi);
        ++added;
    }

    m_explicitPairs = pairs;
    m_explicitStates = states;
    const int epoch = m_dataEpoch.load(std::memory_order_relaxed);
    rebuildPairList();
    logDetail(QStringLiteral("[%1] Incremental pair update: +%2 pairs, +%3 files")
                .arg(nowStr()).arg(added).arg(scanned.size()));
    lk.unlock();
    // computeAllPixelDiffsAndResort() takes m_mutex itself; never call it while
    // the append lock is still held.
    if (added > 0)
        computeAllPixelDiffsAndResort(epoch);
    return true;
}

void ImageDeduplicateWindow::loadPairSessionWithStates(
    const QVector<QPair<QString, QString>> &pairs,
    const QVector<PairInitialState> &states)
{
    // Same batch: the feature scan and every pixel diff are still valid. Reuse
    // the session, apply the decisions the preview list now has, and stop here.
    if (!m_files.empty() && hasPairBatch(pairs)) {
        m_explicitStates = states;
        applyPairStates(states);
        ++m_sessionSerial;
        m_sessionActive = true;
        m_importSessionActive = true;
        m_importScanDone.store(true, std::memory_order_relaxed);
        m_fileOpMode = FileOpMode::Deferred;
        openSessionLog(QStringLiteral("pairs_reuse"));
        logLine(QStringLiteral("Reuse loaded batch: %1 pair(s)").arg(pairs.size()));
        return;
    }

    // Same batch plus new pairs: append them (and scan only the new files)
    // instead of rebuilding and re-scanning the whole batch.
    if (!m_files.empty() && isPairSuperset(pairs)
        && appendPairsIncremental(pairs, states)) {
        ++m_sessionSerial;
        m_sessionActive = true;
        m_importSessionActive = true;
        m_importScanDone.store(true, std::memory_order_relaxed);
        m_fileOpMode = FileOpMode::Deferred;
        openSessionLog(QStringLiteral("pairs_append"));
        return;
    }

    QStringList paths;
    paths.reserve(pairs.size() * 2);
    for (const auto &p : pairs) {
        if (!p.first.isEmpty())  paths << p.first;
        if (!p.second.isEmpty()) paths << p.second;
    }
    paths.removeDuplicates();

    /*
     * The same set of semantics as loadImportSession: Deferred + session tag,
     * When closing the window, notify the session through importSessionClosed to execute the deletion plan.
     */
    ++m_sessionSerial;   // New session: The external consumer recognizes that "the window is no longer mine"
    m_sessionActive = true;   // The queue determines "whether the window is busy or not" based on this.
    m_fileOpMode = FileOpMode::Deferred;
    m_importSessionActive = true;
    m_importScanDone.store(false, std::memory_order_relaxed);

    std::unique_lock<std::shared_mutex> lk(m_mutex);
    m_dataEpoch.fetch_add(1, std::memory_order_relaxed);
    clearState();
    openSessionLog(QStringLiteral("pairs"));

    // clearState After setting: at the end of the scan onWorkerScanFinished To use it to build pair
    m_explicitPairs = pairs;
    m_explicitStates = states;

    logLine(QStringLiteral("Compare %1 pair(s) / %2 file(s)").arg(pairs.size()).arg(paths.size()));
    setProgressPhaseScanning();

    m_worker->startScanFiles(paths, m_dataEpoch.load(std::memory_order_relaxed));
}

/* ==================================================================
 * clear file:A=Compressed package content / B=Scattered image
 * ================================================================== */
void ImageDeduplicateWindow::loadZipCompareSession(const QVector<ZipCompareFolder> &folders)
{
    m_explicitPairs.clear();
    m_explicitStates.clear();

    ++m_sessionSerial;   // New session: The external consumer recognizes that "the window is no longer mine"
    m_sessionActive = true;   // The queue determines "whether the window is busy or not" based on this.
    m_fileOpMode = FileOpMode::Deferred;
    m_importSessionActive = true;
    m_importScanDone.store(false, std::memory_order_relaxed);

    std::unique_lock<std::shared_mutex> lk(m_mutex);
    m_dataEpoch.fetch_add(1, std::memory_order_relaxed);
    clearState();
    openSessionLog(QStringLiteral("zip"));
    /*
     * clearState will reset m_zipCompareMode (it belongs to the "last round of data set" state),
     * So it must be opened again here.
     */
    m_zipCompareMode = true;

    int dirsA = 0, dirsB = 0;
    for (const ZipCompareFolder &f : folders) {
        if (f.compareSide == 0) ++dirsA;
        else                    ++dirsB;
    }

    logLine(QStringLiteral("clear file compare: A %1 dir(s) / B %2 dir(s)").arg(dirsA).arg(dirsB));
    setProgressPhaseScanning();

    m_worker->startScan(folders, m_dataEpoch.load(std::memory_order_relaxed));
}

void ImageDeduplicateWindow::buildPairsFromExplicitList(int epoch){
    Q_UNUSED(epoch);

    m_pairs.clear();
    if (m_explicitPairs.isEmpty() || m_files.empty())
        return;

    auto norm = [](const QString &p) {
        // Windows path is not case sensitive
        return QDir::cleanPath(p).toLower();
    };

    QHash<QString, int> indexByPath;
    indexByPath.reserve(static_cast<int>(m_files.size()));
    for (int i = 0; i < (int)m_files.size(); ++i)
        indexByPath.insert(norm(m_files[i].currentPath), i);

    QHash<QString, PairInitialState> stateByPair;
    stateByPair.reserve(m_explicitStates.size());
    for (const PairInitialState &state : std::as_const(m_explicitStates))
        stateByPair.insert(norm(state.pathA) + QLatin1Char('\n') + norm(state.pathB), state);

    for (const auto &pr : std::as_const(m_explicitPairs)) {
        const int a = indexByPath.value(norm(pr.first), -1);
        const int b = indexByPath.value(norm(pr.second), -1);
        if (a < 0 || b < 0 || a == b) continue;

        const FileEntry &fa = m_files[a];
        const FileEntry &fb = m_files[b];

        auto pi = std::make_shared<PairInfo>();
        pi->idxA = a;
        pi->idxB = b;
        const auto stateHit = stateByPair.constFind(
            norm(pr.first) + QLatin1Char('\n') + norm(pr.second));
        if (stateHit != stateByPair.constEnd()) {
            pi->state = PairState(stateHit->state);
            pi->removedMask = quint8(stateHit->removedMask);
        }
        pi->pHashDistance = dedup::hammingDistance(fa.pHash, fb.pHash);
        pi->dHashDistance = dedup::hammingDistance(fa.dHash, fb.dHash);
        if (!fa.orbDescriptors.empty() && !fb.orbDescriptors.empty()) {
            const dedup::OrbVerifyResult r = dedup::verifyOrbPair(
                fa.orbDescriptors, fa.orbPoints, fb.orbDescriptors, fb.orbPoints);
            pi->orbMatchRatio = r.inlierRatio;
            pi->orbInliers    = r.inliers;
        }
        m_pairs.push_back(pi);
    }

    // The most similar ones are ranked first. Users first look at the pairs that are most likely to be deleted.
    std::sort(m_pairs.begin(), m_pairs.end(),
              [](const std::shared_ptr<PairInfo> &x, const std::shared_ptr<PairInfo> &y) -> bool
    {
        if (!x) return false;
        if (!y) return true;
        if (x->pHashDistance != y->pHashDistance)
            return x->pHashDistance < y->pHashDistance;
        if (x->dHashDistance != y->dHashDistance)
            return x->dHashDistance < y->dHashDistance;
        return x->idxA < y->idxA;
    });
}

void ImageDeduplicateWindow::clearState()
{
    /*
     * Before entering the next round (the same window is reused by load()), first settle the accounts of the previous round:
     * The complete duplicate ownership of 4.2 will be determined according to the previous round of manual decision-making. Once m_files/m_pairs is cleared,
     * Can't figure it out anymore.
     *
     * The caller (load/ constructor) already holds the m_mutex exclusive lock, so you can only adjust it here and cannot lock it yourself.
     * version; these migrated/removed rename will be queued before the following waitForDone(),
     * That wait ensures that the execution is actually completed.
     */
    if (!m_exactDupMoves.isEmpty() && !m_autoDupFinalized) {
        logDetail(QStringLiteral("[%1] A new round begins: Completely repeat the attribution according to the manual decision-making of the previous round.")
                    .arg(nowStr()));
        finalizeExactDuplicateOwnership(/*uiRefresh=*/false);
    }

    // Block the switching state of "Waiting for display image loading" (there should be no more pending after new data set/stop)
    m_pendingDisplayIndex = -1;
    m_pendingDisplayEpoch = -1;
    /*
     * The suspension status of the last round of "Waiting for download before moving forward" is invalidated: m_files/m_pairs will be rebuilt soon.
     * The old op.pair no longer belongs to the new data set.
     */
    m_awaitFileOpPair.reset();
    m_pairFileOpsInFlight.clear();
    m_displayLoadFailedIndices.clear();
    /* Log signature of directory group sorting: you must re-enter when changing the data set */
    m_lastFolderRankLog.clear();
    /* The A/B group mode of clear file belongs to the "data set of this round" and must be reset when changing the data set. */
    m_zipCompareMode = false;
    /* The file subscript has been changed, and the ORB results of the previous round are all invalid. */
    m_orbVerifyCache.clear();

    /*
     * If the data set is changed, the filtering session will be directly invalidated.
     * We do not do "swap back to A/B" here - PairInfo will be thrown away immediately along with m_pairs, there is no point in changing it back;
     * But the button copy and the filter mark of the list must be reset, otherwise when the new data set comes in, remove A will still read finished.
     */
    if (m_filter.active) {
        logLine(QStringLiteral("[%1] Dataset reset").arg(nowStr()), true);
        m_filter = PairFilterSession();
    }
    updateFilterUi();

    /*
     * Wait for the file movement in transit to finish.
     * Physical movement is a decision that the user has already made and cannot be thrown away just because the data set is changed——
     * And it must also be ensured that when m_files is cleared below, the queue/in-transit table is already consistent.
     * The waiting here is bounded (only the few times rename left in the queue).
     */
    if (m_fileOpPool) m_fileOpPool->waitForDone();

    if (m_pixelThreadPool) {
        m_pixelThreadPool->waitForDone();  // Wait for all pixel tasks to complete
    }
    {
        std::lock_guard<std::mutex> lkOp(m_fileOpMutex);
        m_fileOpQueue.clear();
        m_fileOpInFlight.clear();
        m_fileOpReservedTargets.clear();
        m_fileOpWorkerActive = false;
    }
    /*
     * Deferred eviction registrations from exact-duplicate ownership changes
     * (see finalizeExactDuplicateOwnership):
     * The key values are all fileIdx from the previous round. They are all invalid after the generation change - just give up and don't use it on the new data set.
     * Execute eviction. Even if the physical result callback of the migration arrives late, the epoch check will block it.
     */
    m_pendingEvictAfterRestore.clear();
    {
        std::unique_lock<std::mutex> lkQ(m_queue.mtx);
        std::queue<std::shared_ptr<PairInfo>>().swap(m_queue.q);
    }
    {
        std::lock_guard<std::mutex> lkQ(m_pixelQueuedMutex);
        m_pixelQueued.clear();
    }
    {
        std::lock_guard<std::mutex> lkC(cacheMutex);// Cache lock, locked when accessing cachedFileIndices and cachedFileIndices_forPixCompute
        cachedFileIndices.clear();
        cachedFileIndices_forPixCompute.clear();
        trackedPixCacheIndices.clear();
    }
    m_files.clear();   // FileEntry is destructed, cv::Mat reference count returns to zero, and memory is truly released
    // When this function is called, m_mutex has been exclusively locked by the caller (load/ constructor).
    // So here you can only adjust the *Locked version, and you can no longer get m_mutex by yourself.
    clearDisplayPairImagesLocked();
    m_pairs.clear();
    {
        std::lock_guard<std::mutex> lkCache(m_displayCacheMutex);
        m_displayCacheIndex.clear();
    }
    if (m_pairList) m_pairList->clearPairs();   // Reset image pair list
    m_pixDiffDoneCount.store(0);
    m_pixDiffExpectedCount.store(0);
    m_pixDiffPhaseStarted = false;
    m_pixA = QPixmap();
    m_pixB = QPixmap();
    m_showingA = true;
    m_awaitingPaintSerial = 0;
    m_currentPairImageUnavailable = false;
    m_currentPairImageLoading = false;
    if (m_display) m_display->setStatusBadge(QString());
    /*
     * The previous round may have been stopped/changed the data set in the middle of "cutting pictures and waiting for the screen to appear", and the button was still locked.
     * This must be unlocked, otherwise all the operation buttons will be gray at the beginning of the new round, and you will never be able to wait.
     * That will unlock paint.
     */
    m_switchInfoPending = false;
    m_pendingInfoValid = false;
    m_pendingInfo.clear();
    setPairActionButtonsEnabled(true);
    m_currentIndex = -1;
    ui.pte_log->clear();
    auto lay = ui.info_widget->layout();
    if (lay) {
        for (int i = 0; i < lay->count(); ++i) {
            QLayoutItem *it = lay->itemAt(i);
            if (QLabel *label = qobject_cast<QLabel*>(it->widget())) {
                label->clear();
            }
        }
    }
}
void ImageDeduplicateWindow::on_btn_stop_clicked()
{
    m_worker->cancel();

    /*
     * Stop background tasks first, then clear state under the exclusive lock; the order matters:
     * - The background decoding/pixel tasks will all apply for m_mutex, and waiting for them while holding the exclusive lock is a deadlock;
     * - clearState() empties m_files/m_pairs and must run under the lock to avoid background reads.
     * m_dataEpoch is incremented together: the pixel/sorting thread of detached relies on it to determine that it is obsolete.
     * Otherwise, after taking the lock, it will continue to use the cleared subscript to access m_files/m_pairs.
     */
    if (m_pixelThreadPool) m_pixelThreadPool->waitForDone();
    if (m_fileOpPool)      m_fileOpPool->waitForDone();

    {
        std::unique_lock<std::shared_mutex> lk(m_mutex);
        MMutexScope mScope(g_iwdMMutexDepth);
        m_dataEpoch.fetch_add(1, std::memory_order_relaxed);
        clearState();
    }

    /*
     * In session mode Stop = end the current task (same path as btn_next_task):
     * If the scanning phase point Stop only clears the status of cancel+, m_sessionActive is still true.
     * External sessions (clear file / import organize) never receive windowClosed/importSessionClosed
     * It just stays in waiting forever, and the button still says "End current task" - the user must click it manually again.
     * Now directly close(), from closeEvent -> runCloseSequence to complete the finishing semantics
     * (Import the sorted closed window inquiry, windowClosed/importSessionClosed, pump next round queue);
     * closeHandler of the session is ignored when "Continue Comparison" (KeepOpen) is selected - that is the user's own choice.
     *
     * Note two points:
     * - close() must be adjusted after the exclusive lock is released: runCloseSequence. If you want to get the shared m_mutex,
     * Holding the exclusive lock and then adjusting it is a deadlock in the same thread SRWLock;
     * - Non-session scenarios such as ordinary deduplication (m_sessionActive == false) maintain the original behavior:
     * Stop scanning, clear the status, keep the window, and do not send any session signals.
     */
    if (m_sessionActive)
        close();
}



void ImageDeduplicateWindow::onWorkerScanProgress(int done, int total)
{
    requestProgressRefresh(/*scanning=*/true, done, total);
    // Progress is shown by the progress bar; per-10-file lines flooded pte_log.
}

void ImageDeduplicateWindow::onWorkerLog(const QString &msg)
{
    writeDetailedLog(msg, 0);
    // Detailed scan statistics stay in the log file; the window already shows
    // the concise "Scan done: N files" summary. Exceptions still surface.
    if (msg.contains(QStringLiteral("exception")) || msg.contains(QStringLiteral("Exception")))
        appendPanelLog(sanitizePanelLogLine(msg));
}

void ImageDeduplicateWindow::computeAllPixelDiffsAndResort(int epoch)
{
    // Snapshot the tasks already in the pixel queue to avoid double submission from displayPairByIndex()
    std::unordered_set<std::shared_ptr<PairInfo>> queuedSnapshot;
    {
        std::lock_guard<std::mutex> lkQ(m_pixelQueuedMutex);
        queuedSnapshot = m_pixelQueued;
    }

    // First take a snapshot of the tasks to be calculated
    std::vector<std::shared_ptr<PairInfo>> tasks;
    {
        std::shared_lock<std::shared_mutex> lk(m_mutex);
        if(epoch!=m_dataEpoch)
            return;
        tasks.reserve(m_pairs.size());

        /*
         * pix diff covers all similar pairs, regardless of folder direction.
         *
         * The directory direction determines "who is on the left A/B, and which side is completely repeated", it does not affect "which pairs are similar".
         * Directory pairs without direction (insufficient similarity rate, user jump) also need to participate:
         * · When sorting the list, use pix as the similarity key within the group;
         * · The control sample with "identical pixels" must be recognized by auto remove (see
         * on_btn_auto_rm_clicked pixelIdentical branch, keeping the smaller copy).
         * Only pairs that cannot be computed (out of memory) are left for repair on the next switch.
         */
        for (auto &pi : m_pairs) {
            if (!pi) continue;

            // If you have already finished the calculation, just skip it.
            {
                std::lock_guard<std::mutex> lkState(pi->stateMutex);
                if (pi->pixelRatioComputed) continue;
            }

            // Those that have been sent to the queue by displayPairByIndex() or other logic will be skipped to avoid repeated submissions.
            if (queuedSnapshot.find(pi) != queuedSnapshot.end()) {
                continue;
            }

            tasks.push_back(pi);
        }
    }

    if (tasks.empty()) {
        // -1 = "Start from the next pair currently displayed"; Inside the function, press m_mutex -> currentIndexMutex to lock
        sortPairsFromIndex(/*startIndex=*/-1, epoch);
        return;
    }

    /*
     * ===== The denominator of the progress bar: the final time before starting =====
     *
     * Total = the logarithm that has to be calculated in this round (tasks of the task to be built + the logarithm that has been calculated in other threads
     * queuedSnapshot). The denominator is fixed up front and workers never increment it. If the denominator follows each
     * worker, denominator and numerator differ only by the concurrency count and the bar freezes at 99%.
     * It would stop at 99% and no longer reflect real progress.
     */
    const int totalToDo = (int)(tasks.size() + queuedSnapshot.size());
    {
        m_pixDiffDoneCount.store(0);
        m_pixDiffExpectedCount.store(totalToDo);
        m_pixDiffBulkPhase.store(true);
        // Reset the progress bar to 0/N so the user can see that this phase just started
        requestProgressRefresh(/*scanning=*/false, 0, std::max(1, totalToDo));
    }

    for (auto &t : tasks) {
        m_queue.q.push(std::move(t));
    }
    m_queue.finished = true;

    /*
     * Concurrency must be based on memory, not CPU cores: this pipeline is memory-bound.
     *
     * Measurement (32MP / 4626x7016, bench10):
     * one pixel diff task peaks at about 714MB extra (about 370MB after optimization),
     * Because every step of normalizeToBGR / makeAlignedPair / computePixelDiff
     * Newly allocate a whole picture of 93MB.
     * Pressing hardware_concurrency() to open a thread (16 cores) is 11GB, and the allocation will inevitably fail;
     * Failure will be swallowed silently by catch(...) of normalizeToBGR, and the upper layer will
     * It is permanently recorded as "pix diff = 1" (this is what actual users encountered).
     *
     * Concurrency is therefore limited by a memory budget (default 1.5GB); per task, estimate from
     * Maximum number of picture pixels x 12 bytes estimate (32MP ≈ 370MB), upper and lower limits [1, 4].
     */
    const unsigned hc = std::thread::hardware_concurrency();
    SIZE_T maxPixels = 0;
    {
        std::shared_lock<std::shared_mutex> lk(m_mutex);
        for (const auto &pi : tasks) {
            if (!pi) continue;
            const int ia = pi->idxA, ib = pi->idxB;
            for (int f : {ia, ib}) {
                if (f < 0 || f >= (int)m_files.size()) continue;
                const QSize sz = m_files[f].size;
                maxPixels = std::max<SIZE_T>(maxPixels,
                                             (SIZE_T)sz.width() * (SIZE_T)sz.height());
            }
        }
    }
    /*
     * Unknown sizes (m_files[].size == 0) need a conservative estimate.
     *
     * Otherwise perTaskMB will be counted as 1 MB → memCap = 1500 → concurrency is only subject to the upper limit of CPU,
     * 8 worker cost several hundred each. If MB is opened at the same time, the allocation fails directly - in the log
     * "The maximum image size is 0.0 MP, and a single task is about 1 MB" This is where the "matrix unavailable" that follows comes from.
     * The file size that failed to decode during the scanning phase is 0 (see dedupworker.cpp).
     */
    static const SIZE_T kUnknownSizePixels = (SIZE_T)8 * 1000 * 1000;   // Press 8 MP for details
    const bool sizeUnknown = (maxPixels == 0);
    if (sizeUnknown) maxPixels = kUnknownSizePixels;

    const SIZE_T perTaskMB = std::max<SIZE_T>(1, maxPixels * kPixelDiffBytesPerPixel / (1024 * 1024));
    const SIZE_T budgetMB   = kPixelDiffMemoryBudgetMB;
    const size_t memCap     = (size_t)std::max<SIZE_T>(1, budgetMB / perTaskMB);
    /*
     * The upper limit of CPU is only given to half the number of cores.
     *
     * These worker are "pure calculations, no waiting for IO". After the number of cores is fully activated (8 out of 12 cores),
     * UI threads, display image decoding (m_pixelThreadPool 4 threads), and thumbnail loading are all competing for CPU,
     * The performance is "the progress bar is running, but no response occurs when pressing any keys/the picture never appears on the screen."
     * Leaving half of the cores for interaction and screen display, the total time consumption is almost the same.
     */
    const size_t cpuCap     = (size_t)std::max<unsigned>(1u, (hc ? hc : 4u) / 2u);
    const size_t workerCount = std::max<size_t>(
        1,
        std::min<size_t>({ tasks.size(), cpuCap, memCap, kPixDiffMaxWorkers })
        );

    logDetail(QString("[%1] Pixel comparison: %2 tasks, maximum image %3 MP%4, single task about %5 MB,"
                    "Concurrency %6 (CPU upper limit %7 / memory budget %8 MB)")
                .arg(nowStr()).arg(tasks.size())
                .arg(maxPixels / 1000000.0, 0, 'f', 1)
                .arg(sizeUnknown ? QStringLiteral("(The size is unknown, estimated as 8MP)") : QString())
                .arg(perTaskMB).arg(workerCount).arg(cpuCap).arg(budgetMB));

    auto worker = [this,epoch]() {
        /*
         * This layer is std::thread, not QThreadPool:. Exception escape thread entry will also be terminate.
         * computePixelForPair already has try/catch inside, which covers corner paths such as queue operations.
         */
        try {
            for (;;) {
                std::shared_ptr<PairInfo> task;

                {
                    std::unique_lock<std::mutex> lk(m_queue.mtx);
                    m_queue.cv.wait(lk, [&] {
                        return !m_queue.q.empty() || m_queue.finished;
                    });

                    if (m_queue.q.empty()) {
                        return;
                    }

                    task = std::move(m_queue.q.front());
                    m_queue.q.pop();
                }

                computePixelForPair(task,epoch);
            }
        } catch (const std::exception &e) {
            recordTaskException("pixelDiffWorker", e.what());
        } catch (...) {
            recordTaskException("pixelDiffWorker", "non-std exception");
        }
    };

    std::vector<std::thread> workers;
    workers.reserve(workerCount);
    for (size_t i = 0; i < workerCount; ++i) {
        workers.emplace_back(worker);
    }

    QElapsedTimer bulkTimer;
    bulkTimer.start();

    m_queue.cv.notify_all();

    for (auto &t : workers) {
        if (t.joinable()) t.join();
    }

    /*
     * The concurrent phase ends.
     *
     * 1) Turn off the batch flag first: the subsequent final calculation will take the "frozen" path and no longer touch the denominator.
     * 2) Level up done/expected - some tasks may not reach tick due to changes/abnormalities in epoch.
     * You can't let the progress bar always be that few.
     * 3) Press Full to swipe once, and then freeze the calculation. The additional calculation will no longer affect the progress bar.
     */
    m_pixDiffBulkPhase.store(false);
    {
        const int done = m_pixDiffDoneCount.load();
        const int notTicked = m_pixDiffExpectedCount.load() - done;
        /*
         * Do not type this line when the session has ended (closing the window pushed epoch away):
         * At that time, worker was "stopped" rather than "finished". Reporting "0 pairs/0 seconds" would only cause
         * clear file There is an additional record in the log that looks like an error.
         */
        if (epoch == m_dataEpoch.load(std::memory_order_relaxed)) {
            logDetail(QString("[%1] Pixel comparison concurrent phase completed: %2 pair, taking %3 seconds, concurrent %4%5")
                        .arg(nowStr()).arg(done).arg(bulkTimer.elapsed() / 1000.0, 0, 'f', 1)
                        .arg(workerCount)
                        .arg(notTicked > 0
                                 ? QStringLiteral("(%1 tasks have not been reported for completion and have been counted as completed)").arg(notTicked)
                                 : QString()));
            requestProgressRefresh(/*scanning=*/false, done, std::max(1, done));
        }

        m_pixDiffExpectedCount.store(done);
        m_pixDiffProgressFrozen.store(true);
    }

    /*
     * Final calculation: If there is any failure in the concurrent round (the typical reason is memory shortage——
     * Concurrent N tasks each cost several hundred MB, and failure to allocate them is regarded as "cannot be counted"),
     * Here we use a single thread to make up for it: the instantaneous memory usage of a single thread is the smallest and the least likely to fail again.
     *
     * This round is the last insurance for "result correctness": without it, the failed pairs
     * It can only be calculated when the user switches to them next time (shown as "computing..." on the interface).
     *
     * But it [can't] drag on indefinitely: every pair has to be re-decoded (large picture ~1 second), and a failure of thousands of pairs can take dozens of minutes.
     * Therefore, it is closed according to the time budget (see kPixelDiffRepairBudgetMs), and the rest will be calculated after the user switches.
     */
    {
        std::vector<std::shared_ptr<PairInfo>> retry;
        {
            std::shared_lock<std::shared_mutex> lk(m_mutex);
            if (epoch == m_dataEpoch) {
                std::lock_guard<std::mutex> lkQ(m_pixelQueuedMutex);
                for (auto &pi : m_pairs) {
                    if (!pi) continue;
                    std::lock_guard<std::mutex> lkState(pi->stateMutex);
                    if (pi->pixelRatioComputed) continue;
                    if (m_pixelQueued.find(pi) != m_pixelQueued.end()) continue;
                    retry.push_back(pi);
                }
            }
        }
        if (!retry.empty() && epoch == m_dataEpoch) {
            logDetail(QString("[%1] There is %2, the pixel comparison of the picture is not calculated, single-thread computation (up to %3 pairs / %4 seconds)")
                        .arg(nowStr()).arg(retry.size()).arg(kPixelDiffMaxSerialRetries)
                        .arg(kPixelDiffRepairBudgetMs / 1000));
            QElapsedTimer repairTimer;
            repairTimer.start();
            int done = 0;
            int skipped = 0;
            for (auto &pi : retry) {
                if (epoch != m_dataEpoch) break;
                if (done >= kPixelDiffMaxSerialRetries
                    || repairTimer.elapsed() > kPixelDiffRepairBudgetMs) {
                    skipped = (int)retry.size() - done;
                    break;
                }
                computePixelForPair(pi, epoch);
                ++done;
            }
            if (skipped > 0) {
                logDetail(QString("[%1] Compensation is closed in advance: %2 pairs have been compensated, and %3 pairs are left to be calculated."
                                "(It will be automatically compensated when switching to those pictures)")
                            .arg(nowStr()).arg(done).arg(skipped));
            }
        }
    }

    // Unfreezing: Afterwards, the user's single pair of requests (picture cuts) in the session will be counted as usual and will not go backwards (see tick)
    m_pixDiffProgressFrozen.store(false);

    // Complete the rearrangement in the background thread (inside the function, press m_mutex -> currentIndexMutex to lock)
    QElapsedTimer sortTimer;
    sortTimer.start();
    sortPairsFromIndex(/*startIndex=*/-1, epoch);
    if (epoch == m_dataEpoch) {
        logDetail(QString("[%1] Pixel comparison sorting completed: %2 seconds (total time %3 seconds)")
                    .arg(nowStr()).arg(sortTimer.elapsed() / 1000.0, 0, 'f', 2)
                    .arg(bulkTimer.elapsed() / 1000.0, 0, 'f', 1));
        logDetail("All pixels have been calculated and sorted");
    }

    // pixel diff After calculation and rearrangement, the position of each item in m_pairs may have changed;
    // Here, the GUI thread rebuilds the list and resynchronizes the selected items (this function runs in the background thread and cannot directly touch UI).
    QPointer<ImageDeduplicateWindow> self(this);
    QTimer::singleShot(0, this, [self, epoch]() {
        if (!self) return;
        if (epoch != self->m_dataEpoch) return;

        /*
         * There is no more automatic removal of "identical pixels".
         *
         * In the scanning phase, you can only rely on SHA256 to find pairs with the same bytes; the bytes are different but decoded pixel by pixel.
         * Which copy to keep that is consistent (the same picture has been re-encoded) depends on the file size, which may be opposite to the direction of the collection.
         * Therefore, it is always left in the comparison list and processed by the user according to auto remove (see
         * pixelIdentical branch of on_btn_auto_rm_clicked), and participate in normal sorting.
         */

        /*
         * ===== Return to "the first Pending" after rearrangement =====
         *
         * The rearrangement is a rearrangement of the entire table: the sort key is changed from pHash to pix, and the order of the list is completely changed.
         * The row position and "current pair" have no reference meaning. Go back to the first one in the list Pending
         * pair (equivalent to pressing Home and then next); the current pair is maintained only when there is no Pending.
         */
        int target = -1;
        {
            // After sorting, all pair subscripts have changed, and the content in the display cache no longer corresponds to it, so clear it and rebuild directly.
            self->clearDisplayCache();

            std::unique_lock<std::shared_mutex> lk(self->m_mutex);
            std::lock_guard<std::mutex> lkIndex(self->currentIndexMutex);
            self->rebuildPairList();

            /*
             * Cannot jump in the filtering state: the list only displays the pairs in the filtered set at the moment.
             * Jumping to pair outside the collection will directly separate the current pair and the selected row (and sortPairsFromIndex
             * During the filtering process, the entire table reordering is skipped, the order remains unchanged, and there is no need to "go back to the beginning").
             */
            if (!self->m_filter.active) {
                for (int i = 0; i < (int)self->m_pairs.size(); ++i) {
                    const auto &p = self->m_pairs[size_t(i)];
                    if (!p) continue;
                    std::lock_guard<std::mutex> lkState(p->stateMutex);
                    if (p->state == PairState::Pending) { target = i; break; }
                }
            }
            if (target < 0)
                self->syncPairListSelectionNoLock();
        }

        if (target >= 0 && target < (int)self->m_pairs.size()) {
            /*
             * Diagnosis (used to locate "Does not return to the first Pending after rearrangement"):
             * displayPairByIndex is **intentionally not cut** when the display image is not ready (see its comments),
             * It will wait until the background is loaded before calling back. Therefore, it is necessary to distinguish whether "no jump" means not calling or waiting for the picture.
             */
            self->logDetail(QString("[%1] Return to the first one after rearrangement Pending: pair %2").arg(nowStr()).arg(target));
            // displayPairByIndex will take the shared lock, cut currentIndex, select the synchronization list and prefetch the window
            self->displayPairByIndex(target, epoch);
            return;
        }
        self->logDetail(QString("[%1] There is no Pending after rearrangement (keep the current pair)").arg(nowStr()));

        // None Pending (all processed): Rebuild the display window according to the current index
        int center = -1;
        QVector<int> displayWindow;
        {
            std::shared_lock<std::shared_mutex> lk(self->m_mutex);
            std::lock_guard<std::mutex> lkIndex(self->currentIndexMutex);
            if (self->m_currentIndex >= 0 && self->m_currentIndex < (int)self->m_pairs.size()) {
                center = self->m_currentIndex;
                displayWindow = self->collectDisplayWindowPairs(center);
            }
        }
        if (center >= 0)
            self->prefetchDisplayWindow(displayWindow, epoch);
    });
}


void ImageDeduplicateWindow::writeShaSnapshotsFromScan()
{
    QHash<QString, QVector<dedup::ShaWriteItem>> byRoot;
    {
        std::shared_lock<std::shared_mutex> lk(m_mutex);
        for (const FileEntry &fe : std::as_const(m_files)) {
            char zero[32]{};
            if (std::memcmp(fe.SHA256, zero, 32) == 0)
                continue;
            const QString abs = fe.currentPath.isEmpty() ? fe.originalPath : fe.currentPath;
            if (abs.isEmpty())
                continue;
            QString root = fe.rootInputFolder;
            if (root.isEmpty())
                root = QFileInfo(abs).absolutePath();
            root = QDir::cleanPath(QDir::fromNativeSeparators(root));

            dedup::ShaWriteItem it;
            it.relPath = QDir::fromNativeSeparators(QDir(root).relativeFilePath(abs));
            it.rec.size = fe.filesize;
            it.rec.mtimeMs = fe.modTime;
            it.rec.sha256 = QByteArray(fe.SHA256, 32);
            byRoot[root] << it;
        }
    }

    for (auto i = byRoot.constBegin(); i != byRoot.constEnd(); ++i) {
        if (i.value().isEmpty())
            continue;
        QString err;
        const int n = dedup::writeShaRecords(i.key(), i.value(), &err);
        if (n >= 0)
            logDetail(QStringLiteral("[%1] [Cache] current_sha256.json Update %2 Article: %3")
                        .arg(nowStr()).arg(n).arg(QDir::toNativeSeparators(i.key())), true);
        else
            logDetail(QStringLiteral("[%1] [Cache] current_sha256.json Writeback failed: %2")
                        .arg(nowStr()).arg(err), true);
    }
}

void ImageDeduplicateWindow::onWorkerScanFinished(const QVector<FileEntry>& files,int epoch)
{
    /*
     * Everything from the completion of scanning to "FolderCompare pops up/the first pair of images appears" is run synchronously on the UI thread.
     * And the entire section holds the exclusive lock of m_mutex - what the user sees is "scanning completed, the interface is stuck".
     * The timing here is based on stages, and you can directly see which section it is when you get stuck (directory level judgment/pair building/positioning/rebuilding list).
     */
    QElapsedTimer stageTimer;
    stageTimer.start();
    qint64 tAnalyzeMs = 0, tBuildMs = 0, tPostMs = 0, tRebuildMs = 0;

    bool pendingFolderPost = false;   // It needs the ending of "positioning -> moving and completely repeating -> deduplicating resources"
    {
        std::unique_lock<std::shared_mutex> lk(m_mutex);
        if(epoch!=m_dataEpoch)
            return;
        // The scan results have been landed, and the import sorting session can be used to determine "whether there are comparison results when closing the window."
        m_importScanDone.store(true, std::memory_order_relaxed);
        m_files.clear();
        {
            QVector<FileEntry>& signal_arg_files = const_cast<QVector<FileEntry>&>(files);
            for(int i=0;i<files.size();++i)
                m_files.push_back(std::move(signal_arg_files[i]));
            for (auto &fe : m_files) {
                if (fe.originalPath.isEmpty()) fe.originalPath = fe.currentPath;
                if (fe.currentPath.isEmpty()) fe.currentPath = fe.originalPath;
            }
        }
        logLine(QStringLiteral("[%1] Scan done: %2 file(s)").arg(nowStr()).arg(m_files.size()));

        /*
         * remove cover gives explicit A/B. Right: pair must be built as it is.
         * The pHash/dHash threshold of buildPairsFromFiles cannot be used (otherwise the "cropped + mask" cover will be filtered out).
         */
        /*
         * Half selection internal: first makes a directory-level "collection priority" determination, and then creates a picture pair.
         * The judgment result affects the A/B sorting of pair and the direction of auto remove (see folderKeepDirFor).
         */
        analyzeInternalFolders();
        tAnalyzeMs = stageTimer.restart();

        if (m_explicitPairs.isEmpty()) {
            /*
             * Semi-selection mode: Similar image pairs are created first, regardless of whether the directory direction is determined or not.
             *
             * The user's selection of the directory only determines "which side is the collection", which affects the placement of A/B and the complete duplication
             * Attribution does not affect "which pairs are similar". So the order is:
             * Build a pair -> Calculate pix diff -> Manually determine the direction (if necessary) -> Repeat positioning/shifting
             * In this way, when FolderCompareWidget pops up, there will already be a pair of pictures behind it, so there is no need to wait for another round of scanning after selecting.
             */
            if (!m_folderManualViews.isEmpty()) {
                m_waitingFolderDecision = true;
                m_folderPendingEpoch = epoch;
            }
            buildPairsFromFiles(epoch);
            // Repeat positioning/moving, you have to wait for the lock to be released before doing it (applyFolderOrdering, get the exclusive lock yourself)
            pendingFolderPost = true;
        } else {
            buildPairsFromExplicitList(epoch);
        }
    }

    writeShaSnapshotsFromScan();
    tBuildMs = stageTimer.restart();

    /*
     * The ending of 4.1 must be in this order:
     * 1) First move the "collection side" to the A position (applyFolderOrdering)
     * 2) Move and repeat completely - the premise of autoMoveExactDuplicates is that "A is the collection side",
     * If the order is reversed, it will skip every pair because topDirPathOfFile(ia) != keep,
     * The performance is "completely repeated without moving a single file", but there is nothing in the log.
     * 3) Resource files are compared in binary, using a separate channel.
     */
    /*
     * Don’t position or move before the direction is determined. Repeat exactly:
     * m_folderKeep is required for positioning, and "A is the collection side" for shifting and repeating. There is no basis for this at this time.
     * These two things are done in finishFolderDecisionsAndBuildPairs().
     */
    /*
     * clear file mode skips this section: it only does a visual comparison of A ↔ B, which completely duplicates the resource file
     * As early as the binary phase of the session, it was processed according to SHA-256; let these two functions (they will directly
     * Move the file into duplicate/) and run it again, the disk will be changed before the user sees the list.
     */
    if (pendingFolderPost && !m_waitingFolderDecision && !m_zipCompareMode) {
        applyFolderOrdering();

        int resMoved = 0;
        {
            std::unique_lock<std::shared_mutex> lk(m_mutex);
            MMutexScope mScope(g_iwdMMutexDepth);
            autoMoveExactDuplicates();
            resMoved = dedupeResourceFiles();
        }
        if (resMoved > 0) {
            logDetail(QStringLiteral("[%1] Resource file: %2 duplicates moved into duplicate")
                        .arg(nowStr()).arg(resMoved));
        }
    }
    tPostMs = stageTimer.restart();

    /*
     * Note: displayPair / displayPairByIndex / rebuildPairList will internally get m_mutex,
     * So the following paragraph must be executed after "the exclusive lock has been released",
     * Otherwise, if the same thread "takes the shared lock under the exclusive lock", Windows SRWLock will be deadlocked.
     */
    rebuildPairList();

    if (!m_pairs.empty()) {
        /*
         * Lock sequence agreement: displayPairByIndex needs to take the m_mutex shared lock internally and cannot
         * Called within currentIndexMutex (the background sorting thread is "first m_mutex and then
         * currentIndexMutex", holding it backward is a lock sequence reversal deadlock). Here index is a constant 0,
         * The outer lock doesn't protect anything in the first place, so just remove it.
         */
        displayPairByIndex(0,epoch);
    } else {
        logLine("No candidate duplicate pairs found.");
    }
    // Select the first group (do it outside the lock to avoid competing with the lazy loading request of the list)
    syncPairListSelection();
    tRebuildMs = stageTimer.restart();

    /*
     * Segmentation time for post-scan processing.
     *
     * This section (old: "It stuck for a while after scanning") is all executed synchronously in the UI thread, and the first three sections
     * Still holding the m_mutex exclusive lock - the interface was completely unresponsive during this period. With this log, you don’t have to guess anymore:
     * · Directory level judgment is large -> ORB directories in analyzeInternalFolders match in pairs
     * · Build the BK tree/ORB candidate of buildPairsFromFiles + ORB fine ratio
     * · Position/shift duplication is large -> not at all (it only queues rename), unless the disk is extremely slow
     * · Rebuild List Large -> List Model Build/First Display
     */
    if (tAnalyzeMs + tBuildMs + tPostMs + tRebuildMs > 500) {
        logDetail(QStringLiteral("[%1] [Time consuming] Post-scan processing %2ms (catalog-level determination %3 / build pair %4 / position + shift repetition %5 / rebuild list %6)")
                    .arg(nowStr())
                    .arg(tAnalyzeMs + tBuildMs + tPostMs + tRebuildMs)
                    .arg(tAnalyzeMs).arg(tBuildMs).arg(tPostMs).arg(tRebuildMs), true);
    }

    // There are directory pairs that require manual direction determination -> pop up the FolderCompareWidget queue after the scan is completed
    if (m_waitingFolderDecision) {
        logDetail(QStringLiteral("[%1] Directory direction is not determined: already built %2 For similar pictures, waiting for Folder Compare to select")
                    .arg(nowStr()).arg(m_pairs.size()));
        /*
         * When the user selects in FolderCompare, pix diff runs in the background.
         * These pix are not calculated in vain: the directory direction only determines the placement and complete duplication of A/B,
         * It is used in "sorting by similarity within a group" and "even if the pixels are exactly the same".
         */
        startPixelDiffPhaseForFolderMode(epoch);
        QTimer::singleShot(0, this, [this]() { presentNextFolderCompare(); });
        return;
    } else if (!m_folderKeep.isEmpty()) {
        createFloatingLabel(this, QStringLiteral("Catalog judgment: Automatic direction determination %1 Yes, no manual items")
                                      .arg(m_folderKeep.size()));
    }

    // The scanning phase ends -> Switch to the second layer (yellow-green chunk) and start pixel diff calculation
    // Note: The denominator is not m_pairs.size(). Some pair are already calculated when joining the team and will be skipped.
    // If the entire table size is used as the denominator, the progress will never reach 100%. Starting from 0 here,
    // +1 for each pair that is actually accepted (see computePixelForPair / requestComputePixelForPair).
    m_pixDiffDoneCount.store(0);
    m_pixDiffExpectedCount.store(0);
    setProgressPhasePixelDiff();

    // --- Safely collect pair indices that requires computing pixelRatio (inside the lock), but actually call requestComputePixelForPair outside the lock ---
    QPointer<ImageDeduplicateWindow> self(this);
    std::thread([self, epoch]() {
        if (!self) return;
        // The anomaly of detached std::thread will also go to terminate, capture and record it here
        try {
            self->computeAllPixelDiffsAndResort(epoch);
        } catch (const std::exception &e) {
            recordTaskException("computeAllPixelDiffsAndResort", e.what());
        } catch (...) {
            recordTaskException("computeAllPixelDiffsAndResort", "non-std exception");
        }
    }).detach();

}


/*
 * Clear the entire pix calculation using LRU, and "really" release those matrices that are no longer referenced by the preload cache.
 * Directly calling LRUCache::clear() will only clear the table, and the matrix will become unattended memory (until the next clearState).
 * trackedPixCacheIndices records the subscript that has been put into LRU, and uses it to release accurately.
 */
void ImageDeduplicateWindow::releaseAllPixComputeCache(int excludeA, int excludeB)
{
    std::vector<int> victims(trackedPixCacheIndices.begin(), trackedPixCacheIndices.end());
    trackedPixCacheIndices.clear();
    cachedFileIndices_forPixCompute.clear();

    for (int victim : victims) {
        if (victim == excludeA || victim == excludeB) continue;
        if (cachedFileIndices.find(victim) != cachedFileIndices.end()) continue;
        if (victim < 0 || victim >= (int)m_files.size()) continue;
        std::lock_guard<std::mutex> lkVictim(m_files[victim].matMutex);
        if (m_files[victim].isMatLoaded)
            m_files[victim].releaseMat();
    }
}

static inline uint32_t fnv1a32_hash_descriptor(const cv::Mat &descRow, int maxBytes = -1) {
    const uint8_t *p = descRow.ptr<uint8_t>();
    int len = descRow.cols;
    if (maxBytes > 0 && maxBytes < len) len = maxBytes;
    uint32_t h = 2166136261u;
    for (int i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}
void ImageDeduplicateWindow::sortPairsFromIndex(int startIndex, int epoch)
{
    /*
     * ============================ Lock (very important) ============================
     *
     * This function will rearrange m_pairs in place and run in the background thread
     * (detached of computeAllPixelDiffsAndResort std::thread). UI thread
     * (auto remove / remove A/B/both, batch menu) hold share m_mutex traverse m_pairs,
     * Therefore, the sorting must exclusively occupy m_mutex, otherwise it may read the moved shared_ptr or data competition.
     *
     * So:
     * 1) Exclusively acquire m_mutex first (rearrangement must be exclusive);
     * 2) Then take currentIndexMutex and read m_currentIndex;
     * 3) The sequence must be m_mutex -> currentIndexMutex —— and UI thread
     * on_btn_auto_rm_clicked / on_btn_rm_* are completely consistent, and in turn will reverse the lock sequence;
     * 4) Register the internal calls under MMutexScope: (requestComputePixelForPair, etc.)
     * Shared locks will be applied for on demand. Failure to register is "holding the exclusive lock and then taking the shared lock", resulting in a direct deadlock on SRWLock.
     */
    /*
     * Rearrangement is not allowed during the screening period: m_filter.members stores the subscript m_pairs,
     * Once the entire table is rearranged, the filtered set will point to completely different pairs. pix diff The final rearrangement
     * Skip directly when you arrive in the middle of filtering (it will not be supplemented after exiting filtering, and sorting only affects the browsing order).
     */
    if (m_filter.active) {
        logDetail(QStringLiteral("[%1] Filtering in progress, skip this entire table rearrangement").arg(nowStr()));
        return;
    }

    std::unique_lock<std::shared_mutex> lk(m_mutex);
    MMutexScope mScope(g_iwdMMutexDepth);
    std::lock_guard<std::mutex> lkIndex(currentIndexMutex);

    if (epoch != m_dataEpoch.load())
        return;

    const int n = static_cast<int>(m_pairs.size());
    if (n <= 1) return;

    /*
     * ============ Always sort the entire table (startIndex parameters are only reserved for compatibility) ============
     *
     * The sort keys (pix) will arrive one after another during the session. If you only sort the section after m_currentIndex,
     * "Before the current pair" will always stay in the obsolete order. There are two calibers in the same table, and it looks like sorting when looking back.
     * Didn't take effect. Therefore, each time the entire table is rearranged: the cost is O (N log N) once (35000 pairs of about a few hundred milliseconds,
     * And mostly in the background thread), so that the order of the entire table is always consistent. The current pair is shared_ptr to retrieve the new subscript,
     * You still see the same pair before and after rearrangement.
     */
    startIndex = 0;

    const int viewIndex = m_currentIndex;

    auto collectNeededFilesFromPairs = [this](const std::vector<int>& pairIndices) -> std::unordered_set<int>
    {
        std::unordered_set<int> result;
        result.reserve(pairIndices.size() * 2);

        for (int pairIdx : pairIndices) {
            if (pairIdx < 0 || pairIdx >= (int)m_pairs.size()) continue;

            const auto &pi = m_pairs[pairIdx];
            if (!pi) continue;

            result.insert(pi->idxA);
            result.insert(pi->idxB);
        }
        return result;
    };

    auto collectPrefetchPairSet = [this](int centerIndex) -> std::unordered_set<int>
    {
        std::unordered_set<int> result;
        const auto indices = collectPrefetchPairIndices(centerIndex);
        result.reserve(indices.size());
        for (int idx : indices) {
            result.insert(idx);
        }
        return result;
    };

    // Before sorting: record pair and file in the current window
    std::unordered_set<int> beforePairs = collectPrefetchPairSet(viewIndex);
    std::unordered_set<int> beforeFiles = collectNeededFilesFromPairs(
        std::vector<int>(beforePairs.begin(), beforePairs.end())
        );

    // Currently displaying pair, it is recommended to always keep its file cache
    if (viewIndex >= 0 && viewIndex < n) {
        const auto &cur = m_pairs[viewIndex];
        if (cur) {
            beforeFiles.insert(cur->idxA);
            beforeFiles.insert(cur->idxB);
        }
    }

    /*
     * ============================ Sort key snapshot (very important) ============================
     *
     * Never feed live objects in m_pairs directly to std::sort:
     *
     * pixelDiffRatio / pixelRatioComputed is written by the pixel diff task thread, and that thread
     * When writing back ** only holds pair and its own stateMutex, but does not hold m_mutex** (see computePixelForPairCore
     * writeback block at the end). Although this function holds the m_mutex exclusive lock, it cannot stop it——
     * So std::sort is ranked halfway, the ratio is changed, and the same cmp (a, b) will give opposite answers before and after.
     *
     * MSVC std::sort of Debug will check whether the comparator is self-consistent (_DEBUG_LT_PRED):
     * "invalid comparator" + abort().
     * This is the root cause of "after scanning pix diff / click auto remove and then play abort()":
     * displayPairByIndex will cast a new pixel task to m_pixelThreadPool every time the picture is cut.
     * It is completely possible to overlap with the sorting of this function; the larger the amount of data and the more tasks, the higher the probability of collision.
     * The small test set can never be reproduced after a few seconds.
     *
     * Correction method: First read the sort key into the partial snapshot (hold stateMutex when reading fields to ensure that the complete value is read),
     * Sorting only compares snapshots, and finally writes back m_pairs in snapshot order. Once a snapshot is generated, it will not change again.
     * Comparators naturally satisfy strict weak ordering.
     */
    struct SortEntry {
        std::shared_ptr<PairInfo> p;
        int    pHashDistance = 0;
        int    dHashDistance = 0;
        double orbMatchRatio = 0.0;
        double pix           = 1.0;
        QString pathA, pathB;
        /* Half-selected internal: A, B The normalized keys of their respective **immediate parent directory** pairs (A↔B is the same as B↔A) */
        QString dirKey;
        /* Does this pair of directories have a "collection direction" (automatic determination or manual selection) */
        bool   hasKeep = false;
        /* The sort key of this directory group (bigger = newer should be processed first), see foldergroup::Stat::rank() */
        qint64 groupRank = 0;
        int    idxA = 0, idxB = 0;
        /* Its subscript in m_pairs before sorting - used to calculate the replacement of old -> new */
        int    oldIndex = -1;
    };

    /*
     * Sorting contract of half-selected internal mode (different from normal mode, cannot be mixed together):
     *
     * 1) The first key = directory pair (A, B are each directly subordinate to the lexicographic order of the parent directory pair). In this list
     * The "similarity graphs between this pair of directories" will be connected into one piece. The user can finish processing this section before entering the next pair.
     * Directory, it will not be interrupted by pictures in three directories.
     * The granularity is refined from "top-level subdirectory pair" to "direct parent directory pair":
     * D/fa/sub1 ↔ D/fb/sub1 and D/fa/sub2 ↔ D/fb/sub1 are thus divided into two groups,
     * Same caliber as Jump These Folders, "next directory comparison area"
     * (See comments for pairDirSortKey).
     * 2) Intra-group similarity: **pHash -> Pixel difference -> ORB -> dHash**
     * (The smaller pHash/pix/dHash is, the more similar it is; the larger ORB is, the more similar it is).
     * The similarity caliber of the two modes is unified into this order: pix is more likely to be increased by local changes.
     * Using it as the first key will push the "almost identical" pairs to the back.
     *
     * There is no concept of "directory pair" in normal mode (single directories internal all belong to the same group),
     * Arrange directly according to the similarity order above.
     */
    const bool folderMode = isFolderCompareMode();

    /*
     * The grouping key is the first key, so the half-select mode must sort the entire table.
     * Only arranging the section after currentIndex will split the same pair of directories into two places, and the grouping will be meaningless.
     * (Normal mode now also sorts the entire table, see the description above.)
     * The price is that the currently displayed pair may change position - press shared_ptr below to retrieve the new index and then synchronize.
     */

    /*
     * The order between directory groups: it is no longer the dictionary name order, but "how fully this group explains the subset side."
     * See foldergroup.h for a typical scenario - a large number of A-C (filter variants) will push the B-C that should be done first to the back.
     * Scoring only uses pHash/dHash/ORB that is available during the scanning phase, so the order is stable throughout the session.
     * pix diff After calculating and queuing again, the groups will not jump around.
     */
    QHash<QString, qint64> groupRankOf;
    if (folderMode) {
        const auto stats = folderGroupStats();
        groupRankOf.reserve(stats.size());
        for (auto it = stats.constBegin(); it != stats.constEnd(); ++it)
            groupRankOf.insert(it.key(), it.value().rank());

        // Do not brush logs repeatedly in the same order (sorting will be called after cutting/batching)
        QString sig;
        sig.reserve(stats.size() * 48);
        for (auto it = stats.constBegin(); it != stats.constEnd(); ++it) {
            sig += it.key();
            sig += QLatin1Char('#');
            sig += QString::number(it.value().rank());
            sig += QLatin1Char(';');
        }
        if (sig != m_lastFolderRankLog) {
            m_lastFolderRankLog = sig;
            QVector<QPair<qint64, QString>> rank;
            rank.reserve(stats.size());
            for (auto it = stats.constBegin(); it != stats.constEnd(); ++it)
                rank.push_back({it.value().rank(), it.key()});
            std::sort(rank.begin(), rank.end(),
                      [](const QPair<qint64, QString> &a, const QPair<qint64, QString> &b) {
                          if (a.first != b.first) return a.first > b.first;
                          return a.second < b.second;
                      });
            QStringList parts;
            const int show = std::min<int>(6, rank.size());
            for (int i = 0; i < show; ++i) {
                const auto &st = stats.value(rank[i].second);
                const QStringList dirs = rank[i].second.split(QLatin1Char('\n'));
                QString nameA = dirs.value(0);
                QString nameB = dirs.value(1);
                nameA = nameA.mid(nameA.lastIndexOf(QLatin1Char('/')) + 1);
                nameB = nameB.mid(nameB.lastIndexOf(QLatin1Char('/')) + 1);
                parts << QStringLiteral("%1↔%2 covers %3 sheets/average %4 (file %5)")
                             .arg(nameA, nameB)
                             .arg(st.covered)
                             .arg(st.avgBest, 0, 'f', 3)
                             .arg(st.rank() - qint64(st.covered) * 1000);
            }
            if (rank.size() > show)
                parts << QStringLiteral("…a total of %1 groups").arg(rank.size());
            logDetail(QStringLiteral("[%1] Directory group sorting: %2")
                        .arg(nowStr(), parts.join(QStringLiteral(", "))));
        }
    }

    std::vector<SortEntry> entries;
    entries.reserve(static_cast<size_t>(n - startIndex));

    for (int i = startIndex; i < n; ++i) {
        const std::shared_ptr<PairInfo> &p = m_pairs[i];
        if (!p) continue;

        SortEntry e;
        e.p = p;
        {
            std::lock_guard<std::mutex> lkState(p->stateMutex);
            e.pHashDistance = p->pHashDistance;
            e.dHashDistance = p->dHashDistance;
            e.orbMatchRatio = p->orbMatchRatio;
            e.pix = p->pixelRatioComputed ? p->pixelDiffRatio : 1.0;
            e.idxA = p->idxA;
            e.idxB = p->idxB;
        }
        // Paths are only used to break ties; incidentally do range checks - out of bounds will cause Debug STL to be asserted directly
        if (e.idxA >= 0 && e.idxA < (int)m_files.size()) e.pathA = m_files[e.idxA].currentPath;
        if (e.idxB >= 0 && e.idxB < (int)m_files.size()) e.pathB = m_files[e.idxB].currentPath;
        if (folderMode) {
            e.dirKey = pairDirSortKey(e.idxA, e.idxB);
            e.hasKeep = !folderKeepDirFor(e.idxA, e.idxB).isEmpty();
            e.groupRank = groupRankOf.value(e.dirKey, 0);
        }
        if (m_zipCompareMode) {
            /*
             * The grouping key of clear file = the scanning root directory on the A side (compressed package content).
             * Use rootInputFolder instead of "direct parent directory": after decompressing a compressed package, the internal
             * There are also multiple levels of directories, and those levels should not split the images of the same package into several sections.
             */
            if (e.idxA >= 0 && e.idxA < (int)m_files.size())
                e.dirKey = m_files[e.idxA].rootInputFolder.toLower();
            else
                e.dirKey.clear();
        }
        e.oldIndex = i;
        entries.push_back(std::move(e));
    }

    if ((int)entries.size() != n - startIndex) {
        // The theory cannot be reached: buildPairsFromFiles is only valid for push and pair. When it comes, keep the original order,
        // Never write back m_pairs with misalignment (that will make idxA/idxB and m_files incompatible, and all subsequent steps will be out of bounds).
        logLine(QString("[%1] Sorting aborted: Abnormal number of sort key snapshots (%2 != %3)")
                    .arg(nowStr()).arg(entries.size()).arg(n - startIndex), true, 3);
        return;
    }

    /*
     * Before sorting, write down the pointer of "the current pair": after the whole table is rearranged, the other pairs will be retrieved by pressing the index.
     * Use the pointer to find a new position so that the group the user is looking at will not suddenly change to something else.
     *
     * In the past, this was only done in half-select mode (normal mode only rows the tail, and the current subscript will not change);
     * Now both modes sort the entire table, so both modes must follow back by pointer ——
     * Otherwise the list will "jump to an intermediate index position" (that index now belongs to another pair).
     */
    std::shared_ptr<PairInfo> curPair;
    if (viewIndex >= 0 && viewIndex < n)
        curPair = m_pairs[viewIndex];

    const bool zipMode = m_zipCompareMode;
    auto cmp = [folderMode, zipMode](const SortEntry &a, const SortEntry &b) -> bool
    {
        if (zipMode) {
            /*
             * clear file: is first grouped by the decompression root directory of the A group.
             * pHash (small = more like) -> Pixel difference (small = more like) -> ORB (large = more like) -> dHash.
             * The order within the group is exactly the same as the half-selected/normal mode, and the user does not need to adapt again.
             */
            if (a.dirKey != b.dirKey)
                return a.dirKey < b.dirKey;

            if (a.pHashDistance != b.pHashDistance)
                return a.pHashDistance < b.pHashDistance;

            if (a.pix != b.pix)
                return a.pix < b.pix;

            if (a.orbMatchRatio != b.orbMatchRatio)
                return a.orbMatchRatio > b.orbMatchRatio;

            if (a.dHashDistance != b.dHashDistance)
                return a.dHashDistance < b.dHashDistance;
        } else if (folderMode) {
            /*
             * 0) Rank the groups according to "how well this group explained the subset side" (big = do it first).
             *
             * The order between groups is not in hasKeep or directory name dictionary order: dictionary order will make "A" added to C
             * "Filter" groups of hundreds of pictures are always ranked first; hasKeep will make a filter variant set covering all pictures.
             * It was judged as a collection by the directory, but it was ahead of the real B-C. Now press the number of covers ×
             * Similar quality determines the order (see foldergroup.h). Groups with a collection relationship usually have high coverage.
             * Naturally ranked first.
             *
             * 2) Only when the scores are the same will the "directed" group be given priority (it can directly and automatically move duplicate files),
             * If they are the same again, return to the directory pair dictionary order to ensure that the order is determined.
             */
            if (a.groupRank != b.groupRank)
                return a.groupRank > b.groupRank;

            if (a.hasKeep != b.hasKeep)
                return a.hasKeep;

            if (a.dirKey != b.dirKey)
                return a.dirKey < b.dirKey;

            /*
             * 2) According to the similarity within the group: **pHash (small = more like) -> Pixel difference (small = more like) -> ORB (large = more like)**.
             *
             * The order remains the same as in normal mode:
             * pHash is the "fingerprint of the whole picture", it is more stable to layer it first; pix diff is more likely to be
             * A small amount of pixel noise/local changes are raised and placed on the second button.
             */
            if (a.pHashDistance != b.pHashDistance)
                return a.pHashDistance < b.pHashDistance;

            if (a.pix != b.pix)
                return a.pix < b.pix;

            if (a.orbMatchRatio != b.orbMatchRatio)
                return a.orbMatchRatio > b.orbMatchRatio;

            if (a.dHashDistance != b.dHashDistance)
                return a.dHashDistance < b.dHashDistance;
        } else {
            // Normal mode: pHash -> pix -> ORB -> dHash (the same as the order within the group in half-selected mode)
            if (a.pHashDistance != b.pHashDistance)
                return a.pHashDistance < b.pHashDistance;

            if (a.pix != b.pix)
                return a.pix < b.pix;

            /*
             * ORB The larger the matching rate, the more similar they are, so they are arranged in descending order.
             */
            if (a.orbMatchRatio != b.orbMatchRatio)
                return a.orbMatchRatio > b.orbMatchRatio;

            if (a.dHashDistance != b.dHashDistance)
                return a.dHashDistance < b.dHashDistance;
        }

        if (a.pathA != b.pathA)
            return a.pathA < b.pathA;

        if (a.pathB != b.pathB)
            return a.pathB < b.pathB;

        if (a.idxA != b.idxA) return a.idxA < b.idxA;
        return a.idxB < b.idxB;
    };

    std::sort(entries.begin(), entries.end(), cmp);

    // Write back in the order in which the snapshots are sorted. m_pairs is only moved once here and is no longer read while comparing.
    for (int i = 0; i < (int)entries.size(); ++i)
        m_pairs[startIndex + i] = entries[i].p;

    /*
     * Note the substitution of old -> new (only the sorted section will change).
     *
     * The rearrangement itself will not be miscalculated pixel diff (the task is dispatched according to shared_ptr, and the result is written back to the pair object),
     * But the following UI sub-tables "marked by pair" will all point to other pairs:
     * · m_displayCacheIndex - Display the subscript collection of the graph cache
     * · m_displayPrefetchInFlight - Display image being generated in the background
     * · m_pendingDisplayIndex —— "Which pair are you waiting for to appear on the screen?"
     * · m_displayLoadFailedIndices - subscript that failed to load
     * If you don't move it accordingly, the current pair will be regarded as "not cached" after rearrangement and will be decoded again.
     * (1 second for large image), pruneDisplayCache will also clear the pair of images in the window.
     */
    std::vector<int> newIndexByOld(n, -1);
    for (int i = 0; i < (int)entries.size(); ++i)
        newIndexByOld[entries[i].oldIndex] = startIndex + i;

    auto remapPairIndex = [&](int oldIdx) -> int {
        if (oldIdx < 0 || oldIdx >= n) return oldIdx;
        const int ni = newIndexByOld[oldIdx];
        return ni >= 0 ? ni : oldIdx;    // -1 = Not rearranged (before startIndex), the position remains unchanged
    };

    // After rearranging the entire table, follow the "current pair" back (still holding currentIndexMutex, it is safe to change it simultaneously)
    if (curPair) {
        for (int i = 0; i < n; ++i) {
            if (m_pairs[i] == curPair) {
                m_currentIndex = i;
                break;
            }
        }
    }

    // Press pair to mark the UI sub-table of the account: move it over as a whole (not clear it, so it will not be decoded repeatedly)
    {
        std::lock_guard<std::mutex> lkCache(m_displayCacheMutex);
        if (!m_displayCacheIndex.isEmpty()) {
            QHash<int, bool> remapped;
            remapped.reserve(m_displayCacheIndex.size());
            for (auto it = m_displayCacheIndex.constBegin();
                 it != m_displayCacheIndex.constEnd(); ++it) {
                remapped.insert(remapPairIndex(it.key()), it.value());
            }
            m_displayCacheIndex = remapped;
        }
        /*
         * The flying task cannot be remapped according to old->new.
         *
         * What is captured in the task body is [the subscript when dispatched]. To end guard, press the subscript remove.
         * If 6 in the set is changed to 3, nothing will be deleted from remove(6) at the end of the task.
         * 3 stays in the set forever - every prefetch after this pair is blocked by "already flying",
         * There is no cache, no failure logs, and no retries after the 8 second timeout.
         * m_displayPrefetchInFlight={3}, displayPairReady=0 caught at the scene
         * This is the state.
         *
         * Clear directly: the subscript of the old task is meaningless, let it exit naturally;
         * Subsequently, displayPairByIndex will be redistributed according to the new subscript (decoded at most once).
         */
        m_displayPrefetchInFlight.clear();
    }
    if (m_pendingDisplayIndex >= 0)
        m_pendingDisplayIndex = remapPairIndex(m_pendingDisplayIndex);
    if (!m_displayLoadFailedIndices.isEmpty()) {
        QSet<int> remapped;
        for (int v : std::as_const(m_displayLoadFailedIndices))
            remapped.insert(remapPairIndex(v));
        m_displayLoadFailedIndices = remapped;
    }

    /*
     * The window after sorting must also be retrieved according to the new subscript: if the viewIndex before sorting is used, the same subscript has been
     * If it is another pair, the window will circle the wrong neighbor, the prefetched one is not prefetched, and the image of the current pair may also be
     * pruneDisplayCache is cleared as outside the window.
     */
    const int afterViewIndex = remapPairIndex(viewIndex);

    if (epoch != m_dataEpoch.load())
        return;

    // After sorting: Recalculate pair and file in the current window (using the remapped subscripts)
    std::unordered_set<int> afterPairs = collectPrefetchPairSet(afterViewIndex);
    std::unordered_set<int> afterFiles = collectNeededFilesFromPairs(
        std::vector<int>(afterPairs.begin(), afterPairs.end())
        );

    if (afterViewIndex >= 0 && afterViewIndex < n) {
        const auto &cur = m_pairs[afterViewIndex];
        if (cur) {
            afterFiles.insert(cur->idxA);
            afterFiles.insert(cur->idxB);
        }
    }

    // 1) pair of the newly entered window: Request pixel diff calculation
    for (int pairIdx : afterPairs) {
        if (beforePairs.find(pairIdx) != beforePairs.end()) continue;
        if (pairIdx < 0 || pairIdx >= n) continue;

        auto p = m_pairs[pairIdx];
        if (!p) continue;

        {
            std::lock_guard<std::mutex> lkState(p->stateMutex);
            if (p->state != PairState::Pending) continue;
        }

        requestComputePixelForPair(p,epoch);
    }

    // 3) Newly added/removed file cache: load/release by difference set
    {
        std::lock_guard<std::mutex> lk_c(cacheMutex);

        std::vector<int> toLoad;
        std::vector<int> toUnload;

        for (int fileIdx : afterFiles) {
            if (cachedFileIndices.find(fileIdx) == cachedFileIndices.end()) {
                toLoad.push_back(fileIdx);
            }
        }

        for (int fileIdx : cachedFileIndices) {
            if (afterFiles.find(fileIdx) == afterFiles.end()) {
                toUnload.push_back(fileIdx);
            }
        }

        for (int fileIdx : toLoad) {
            fileLoadMat(fileIdx, epoch);
        }

        for (int fileIdx : toUnload) {
            fileUnloadMat(fileIdx, epoch);
        }
    }
}

/* Whether SHA256 has really been counted (all 0 = not counted this time, cannot be used to judge "the same content") */
static bool shaIsNonZero(const FileEntry &fe)
{
    static const char zero[32]{};
    return std::memcmp(fe.SHA256, zero, 32) != 0;
}

void ImageDeduplicateWindow::buildPairsFromFiles(int epoch)
{
    m_pairs.clear();
    m_exactDupCandidates.clear();
    m_exactDupMoves.clear();
    m_autoDupFinalized = false;

    const int nFiles = static_cast<int>(m_files.size());
    if (nFiles <= 1) return;

    // (1) ensure hashes / sizes present (we already computed pHash & dHash & ORB in worker per earlier change)
    for (int i = 0; i < nFiles; ++i) {
        FileEntry &fe = m_files[i];
        if (fe.size.width() == 0 || fe.size.height() == 0) {
            cv::Mat img = dedup::readImageBGR(dedup::readDataFromPath(fe.currentPath));
            if (!img.empty()) fe.size = QSize(img.cols, img.rows);
        }
    }

    // (2) build BK-tree for pHash and for dHash
    BKTree treeP, treeD;
    for (int i = 0; i < nFiles; ++i) {
        treeP.insert(m_files[i].pHash, i);
        treeD.insert(m_files[i].dHash, i);
    }
    // Parameters (adjustable)
    const int SAMPLE_DESCRIPTORS_PER_IMAGE = 200; // Accurately index the number of descriptors sampled in each image
    const int MAX_BUCKET_BYTES = 8; // Precise index uses the first 8 bytes of the descriptor
    const int TOPK_CANDIDATES = 30; // For each picture, top K candidates are selected for precise comparison.

    /*
     * ===== Descriptor inverted index =====
     *
     * The old implementation only had a table of "precise hashing of the first 8 bytes". It is valid for repetitions of [same pixel grid, same scale]
     * ——The actual measured "pure cropping 60% area" photo and the original image have 49 descriptor prefixes that are exactly the same (ORB descriptor in
     * bit-by-bit identical at the same scale), which is why "the highly cropped original image can be recognized".
     *
     * But it does not work for the "resolution changed/rotated" version: after the same picture is cropped + scaled + rotated 3°, only 2 images remain.
     * hits; and the user's two pairs (different resolutions + slight rotation) are 0 - not a single candidate can come in,
     * The latter set of ORB Jingbi has no chance of running. Additionally these hits are "all or nothing", once pressed
     * With 1/4 sampling (step = rows/200), it is easy to sample none.
     *
     * Therefore, four 32-bit bitband tables are added: the descriptor is divided into 4 segments according to 8 bytes, and each segment is entered into a separate table.
     * As long as the 32 bits of a certain segment happen to not be flipped (the bit flips are scattered, the probability of all hits in a single segment is about 3%~7%),
     * This pair will get the tickets. The number of votes is only used to "determine who deserves to be compared", and the weight is always determined by geometric calibration.
     * So the false positives here only take time and do not affect the accuracy.
     *
     * Table 0 = Accurate prefix (high precision, same-scale cropping depends on it); Table 1..4 = Bitband (tolerant of rotation/resolution).
     * Use "sorted flat array" instead of unordered_map:35000. There are about 35 million pictures,
     * map A few dozen bytes per node will consume memory to GB level, and a flat array only takes 8 bytes.
     * Layout: The high 40 bits are key32, and the low 24 bits are the image subscripts (so the upper limit of the number of images is 16.77 million).
     */
    constexpr int kBandTables = 4;
    /* Each segment is 32 bits (4 bytes), and the step between segments is 8 bytes: starting with 0/8/16/24, just covering all 32 bytes */
    constexpr int kBandStride = 8;
    const int kTableCount = 1 + kBandTables;
    /*
     * Index entry budget. The bitband table defaults to [full index] instead of stride sampling:
     * The actual draft/finished product pair can get 63 votes for a total of 800 items. If you press 1/4 step sampling, it will drop to 0 votes.
     * (The matching descriptors are close to each other in row numbers, and there is a high probability that none of them will be sampled during stride sampling).
     * 35000 pictures ≈ 3400 pictures/picture × 8 bytes ≈ 900MB, so give a budget upper limit,
     * When exceeded, the number of bitband samples will be reduced proportionally to ensure that the memory will not be eaten up.
     */
    const qint64 kIndexEntryBudget = 64000000;   // About 510MB

    int bandSample = dedup::kOrbFeatureCount;
    if (qint64(nFiles) * (qint64(SAMPLE_DESCRIPTORS_PER_IMAGE) + qint64(bandSample) * kBandTables)
        > kIndexEntryBudget) {
        const qint64 budget = kIndexEntryBudget / std::max<qint64>(1, nFiles)
                              - SAMPLE_DESCRIPTORS_PER_IMAGE;
        bandSample = int(std::clamp<qint64>(budget / kBandTables, 200, bandSample));
    }

    constexpr quint64 kIdxMask = 0xFFFFFFu;
    auto packKey = [](quint32 key, int img) -> quint64 {
        return (quint64(key) << 24) | (quint64(img) & kIdxMask);
    };
    /* The 4 bytes starting from the byteOffset byte in the descriptor are regarded as 32-bit unsigned numbers. */
    auto bandKey = [](const cv::Mat &row, int byteOffset) -> quint32 {
        const uchar *p = row.ptr<uchar>(0) + byteOffset;
        return (quint32(p[0]) << 24) | (quint32(p[1]) << 16)
             | (quint32(p[2]) << 8)  |  quint32(p[3]);
    };

    /* Note: It cannot be written as indexTables(size_t(kTableCount)) - that is the most classic vexing parse,
     * The compiler will treat it as "declaring a function named indexTables", and all subsequent subscripts will report errors. */
    std::vector<std::vector<quint64>> indexTables;
    indexTables.resize(size_t(kTableCount));
    if (nFiles < (1 << 24)) {
        for (int i = 0; i < nFiles; ++i) {
            const cv::Mat &desc = m_files[i].orbDescriptors;
            if (desc.empty() || desc.rows <= 0 || desc.cols < kBandTables * kBandStride) continue;

            const int rows = desc.rows;
            const int stepExact = std::max(1, rows / SAMPLE_DESCRIPTORS_PER_IMAGE);
            for (int r = 0; r < rows; r += stepExact) {
                const cv::Mat row = desc.row(r);
                indexTables[0].push_back(packKey(fnv1a32_hash_descriptor(row, MAX_BUCKET_BYTES), i));
            }
            const int stepBand = std::max(1, rows / bandSample);
            for (int r = 0; r < rows; r += stepBand) {
                const cv::Mat row = desc.row(r);
                for (int t = 0; t < kBandTables; ++t)
                    indexTables[size_t(1 + t)].push_back(packKey(bandKey(row, t * kBandStride), i));
            }
        }
        for (auto &t : indexTables) {
            std::sort(t.begin(), t.end());
            t.erase(std::unique(t.begin(), t.end()), t.end());
        }
    }

    /*
     * ============================ Candidate pairs ============================
     *
     * Old implementation: do lower_bound once for each descriptor of each picture (200, 4 bitband tables are taken from table 0
     * Take 800 each), that is, 3400 binary searches for each picture; each time is log2 (several million) times
     * Random access. Actual measurement of 200 pictures = 350ms (about 1.8ms/ pictures), 30,000 pictures is close to 1 minute——
     * And the whole process is on the UI thread, holding the m_mutex exclusive lock.
     *
     * But "Which two pictures share descriptors" itself is a self-join: after the five tables are sorted, scan them linearly.
     * Just vote for two pictures under the same key. Complexity ranges from
     * O(number of pictures × number of descriptors × number of tables × log(number of entries))
     * down to
     * O(number of entries) + O(number of votes)
     * And it has nothing to do with the query order, so there is no need to maintain a hitCount hash table for each picture.
     *
     * The difference between the number of votes and the old implementation is a fixed multiple (the old implementation A->B, B->A is checked once for the same pair of descriptors
     * will be counted twice), the sorting result of top-K remains unchanged.
     */
    constexpr quint64 kPairKeyMask = 0xFFFFFFu;   // The lower 24 bits contain the image subscript (consistent with packKey)
    std::unordered_map<quint64, int> pairVotes;
    pairVotes.reserve(size_t(nFiles) * 4);

    for (const auto &table : indexTables) {
        size_t i = 0;
        const size_t m = table.size();
        while (i < m) {
            const quint64 key = table[i] >> 24;
            size_t j = i + 1;
            while (j < m && (table[j] >> 24) == key) ++j;
            if (j - i >= 2) {
                /* The items in the group are sorted by (key, picture subscript), so the subscripts are naturally in ascending order -> a < b */
                for (size_t x = i; x < j; ++x) {
                    const int a = int(table[x] & kPairKeyMask);
                    for (size_t y = x + 1; y < j; ++y) {
                        const int b = int(table[y] & kPairKeyMask);
                        if (a == b) continue;
                        ++pairVotes[(quint64(a) << 24) | quint64(b)];
                    }
                }
            }
            i = j;
        }
    }

    /* Split the ticket list into "one copy for each picture" and take top-K according to the number of votes (BK plus the ones given by the tree) */
    std::vector<std::vector<std::pair<int, int>>> partnersOf;
    partnersOf.resize(size_t(nFiles));
    for (const auto &kv : pairVotes) {
        const int a = int(kv.first >> 24);
        const int b = int(kv.first & kPairKeyMask);
        partnersOf[size_t(a)].emplace_back(kv.second, b);
        partnersOf[size_t(b)].emplace_back(kv.second, a);
    }
    pairVotes.clear();
    pairVotes.rehash(0);

    /*
     * Candidate pair container.
     *
     * orb is calculated **in parallel** below: ORB The geometric check is the most expensive operation in this step
     * (800x800 bidirectional kNN + RANSAC, actual measurement Debug builds order pair 5~20ms),
     * The magnitude of candidate pairs is "number of files × 30" - tens of thousands of pairs take a few minutes to serialize.
     */
    struct CandPair {
        int a = -1, b = -1;
        int pDist = 0, dDist = 0;
        bool phashOk = false, dhashOk = false;
        int votes = 0;
        dedup::OrbVerifyResult orb;
    };
    std::vector<CandPair> cands;
    cands.reserve(size_t(nFiles) * 8);

    std::unordered_set<uint64_t> seenPairs;   // (min<<32 | max)

    auto considerPair = [&](int ia, int ib, int votes) {
        if (ia == ib) return;
        const int a = std::min(ia, ib), b = std::max(ia, ib);

        /*
         * ===== clear file of A/B group: only compare across groups =====
         * A = Decompressed content of compressed package, B = Scattered image. Within the same group (including those extracted from multiple compressed packages)
         * There will be no alignment between multiple root directories - those pictures are originally different parts of the same work.
         * There is no point in "removing duplicates" from each other, it will only fill up the list.
         */
        if (m_files[a].compareSide >= 0 && m_files[a].compareSide == m_files[b].compareSide)
            return;

        /*
         * ===== Internal deduplication rules (now internal mode per input directory) =====
         * Two files in the same input directory:
         * None(0) -> No comparison (directories are still compared as usual);
         * AcrossTopDirs(1) -> Compare only if they fall in [different top-level subdirectories]
         * (Half-checked: deduplication between top-level subdirectories and no deduplication within a single subdirectory);
         * All(2) -> Compare them all.
         * internalMode When scanning, fill in FileEntry according to cb_internal_x in the directory.
         */
        if (m_files[a].rootInputFolder == m_files[b].rootInputFolder) {
            const int mode = m_files[a].internalMode;
            if (mode == static_cast<int>(InternalDedup::None))
                return;
            if (mode == static_cast<int>(InternalDedup::AcrossTopDirs)) {
                const QString subA = dedup::topLevelSubDirOf(m_files[a].rootInputFolder,
                                                             m_files[a].currentPath);
                const QString subB = dedup::topLevelSubDirOf(m_files[b].rootInputFolder,
                                                             m_files[b].currentPath);
                if (subA.compare(subB, Qt::CaseInsensitive) == 0)
                    return;
            }
        }

        const uint64_t key = ((uint64_t)a << 32) | uint64_t(b);
        if (!seenPairs.insert(key).second) return;   // It has been brought up by another picture

        CandPair c;
        c.a = a;
        c.b = b;
        c.votes = votes;
        c.pDist = dedup::hammingDistance(m_files[a].pHash, m_files[b].pHash);
        c.dDist = dedup::hammingDistance(m_files[a].dHash, m_files[b].dHash);
        c.phashOk = (c.pDist <= m_pHashThreshold);
        c.dhashOk = (c.dDist <= m_dHashThreshold);
        cands.push_back(std::move(c));
    };

    for (int i = 0; i < nFiles; ++i) {
        /* 1) BK tree neighbor of pHash / dHash (these pairs have been finalized, ORB is only used to fill in the display value) */
        std::vector<int> candidatesP, candidatesD;
        treeP.query(m_files[i].pHash, m_pHashThreshold, candidatesP);
        treeD.query(m_files[i].dHash, m_dHashThreshold, candidatesD);
        for (int c : candidatesP) considerPair(i, c, 0);
        for (int c : candidatesD) considerPair(i, c, 0);

        /* 2) top-K describing the sub-inverted index (by number of votes) */
        auto &partners = partnersOf[size_t(i)];
        if (partners.empty()) continue;
        if (int(partners.size()) > TOPK_CANDIDATES) {
            std::partial_sort(partners.begin(), partners.begin() + TOPK_CANDIDATES,
                              partners.end(),
                              [](const std::pair<int,int> &x, const std::pair<int,int> &y) {
                                  if (x.first != y.first) return x.first > y.first;  // Those with more votes are given priority
                                  return x.second < y.second;                       // Press the bid for the same ticket, guaranteed to be reproducible
                              });
            partners.resize(size_t(TOPK_CANDIDATES));
        } else {
            std::sort(partners.begin(), partners.end(),
                      [](const std::pair<int,int> &x, const std::pair<int,int> &y) {
                          if (x.first != y.first) return x.first > y.first;
                          return x.second < y.second;
                      });
        }
        for (const auto &pv : partners) considerPair(i, pv.second, pv.first);
    }
    partnersOf.clear();
    partnersOf.shrink_to_fit();

    /* The total number of candidate pairs (reported in the pair creation log to facilitate the judgment whether the "stuck" is due to too many candidates or a single pair is too slow) */
    const int candTotal = int(cands.size());

    /* ===== ORB Geometry Verification (Parallel) ===== */
    int orbCompareCount = 0;      // The number of times kNN + RANSAC was actually run
    int orbCacheReuse = 0;        // Number of times to reuse directory-level judgment results
    int orbSkippedByGeometry = 0;
    int orbOnlyHits = 0;
    qint64 orbCompareMs = 0;

    {
        dedup::OrbVerifyOptions vopt;
        vopt.minInliers     = m_orbMinInliers;
        vopt.minInlierRatio = m_orbMinInlierRatio;

        std::atomic<size_t> nextTask{0};
        std::atomic<int> skipped{0};
        std::atomic<int> done{0};
        std::atomic<int> cacheHits{0};

        auto runOne = [&](size_t k) {
            CandPair &c = cands[k];
            dedup::OrbVerifyResult orbRes;
            if (!m_files[c.a].orbDescriptors.empty() && !m_files[c.b].orbDescriptors.empty()) {
                /*
                 * ORB fine comparison is run on all candidates.
                 *
                 * Original size/aspect ratio, pHash/dHash can only be used as evidence of low cost, not the other way around
                 * Rejected ORB: The same picture after cropping/recoding the large picture, the original area ratio and the distance of pHash
                 * They may all be poor, but the features have been uniformly shrunk to the long side 1024, and the geometric check still holds.
                 * Scale plausibility is taken care of by verifyOrbPair's own scale checksum.
                 *
                 * When there are too few feature points (solid color/minimalist image), the matching rate has no statistical significance:
                 * A dozen or so points may give a very high ratio "fully matched", but that is noise and not evidence.
                 */
                const bool enoughKeypoints = (m_files[c.a].orbDescriptors.rows >= 20
                                              && m_files[c.b].orbDescriptors.rows >= 20);
                if (enoughKeypoints) {
                    /*
                     * Half-selection mode: Directory-level collection judgment has just been run on the same pair of pictures ORB,
                     * The result is in m_orbVerifyCache (only read concurrent access, writing only occurs in
                     * Single-threaded phase of analyzeInternalFolders).
                     */
                    const quint64 ck = (quint64(std::min(c.a, c.b)) << 32)
                                       | quint64(std::max(c.a, c.b));
                    const auto hit = m_orbVerifyCache.constFind(ck);
                    if (hit != m_orbVerifyCache.constEnd()) {
                        orbRes = hit.value();
                        cacheHits.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        orbRes = dedup::verifyOrbPair(m_files[c.a].orbDescriptors,
                                                      m_files[c.a].orbPoints,
                                                      m_files[c.b].orbDescriptors,
                                                      m_files[c.b].orbPoints, vopt);
                        done.fetch_add(1, std::memory_order_relaxed);
                    }
                } else {
                    skipped.fetch_add(1, std::memory_order_relaxed);
                }
            }
            c.orb = orbRes;
        };

        if (!cands.empty()) {
            /*
             * Number of threads: UI The thread is currently waiting for this batch to be completed, so it can eat all cores; but one core is still left
             * Give it to the event loop/other background pools, and the upper limit is 8 - there is no benefit any more (the memory bandwidth will be saturated first).
             */
            const unsigned hc = std::thread::hardware_concurrency();
            const int want = std::clamp(int(hc ? hc : 4u) - 1, 1, 8);
            const int threads = std::min<int>(want, int(cands.size()));

            QElapsedTimer phaseT;
            phaseT.start();   // The default constructed QElapsedTimer is "invalid", otherwise start will get garbage value
            if (threads <= 1) {
                for (size_t k = 0; k < cands.size(); ++k) runOne(k);
            } else {
                std::vector<std::thread> pool;
                pool.reserve(size_t(threads));
                for (int t = 0; t < threads; ++t) {
                    pool.emplace_back([&]() {
                        try {
                            for (;;) {
                                const size_t k = nextTask.fetch_add(1, std::memory_order_relaxed);
                                if (k >= cands.size()) break;
                                runOne(k);
                            }
                        } catch (const std::exception &e) {
                            recordTaskException("buildPairsOrb", e.what());
                        } catch (...) {
                            recordTaskException("buildPairsOrb", "non-std exception");
                        }
                    });
                }
                for (auto &th : pool) th.join();
            }
            orbCompareMs = phaseT.elapsed();
            orbCompareCount = done.load();
            orbCacheReuse  = cacheHits.load();
            orbSkippedByGeometry = skipped.load();
        }
    }

    /* ===== Use ORB to finalize the result ===== */
    for (const CandPair &c : cands) {
        const int a = c.a, b = c.b;
        const dedup::OrbVerifyResult &orbRes = c.orb;

        // decide duplicate if ANY criterion satisfied (pHash OR dHash OR ORB)
        const bool orb_ok = orbRes.matched;
        if (orb_ok && !c.phashOk && !c.dhashOk)
            ++orbOnlyHits;    // Only the pairs that ORB can recognize (crop/add borders), use it to determine whether pre-screening hurts recall

        if (!(c.phashOk || c.dhashOk || orb_ok))
            continue;

        /*
         * Complete duplication (same bytes) does not create a picture pair: there is no "which picture to choose" problem for this kind of pair.
         * After scanning, autoMoveExactDuplicates() directly moves it into duplicate according to the collection direction.
         *
         * SHA256 All 0 means "not counted this time" (unchecked cache), which cannot be regarded as the same content.
         *
         * Only do this in "execute immediately" normal/semi-selected deduplication:
         * The complete duplication of the import grooming (Deferred) is handled by its own binary stage,
         * There is still a need for these pairs to remain in the list to participate in plan generation.
         */
        const bool immediateMode =
            (m_fileOpMode == FileOpMode::Immediate) && !m_importSessionActive;
        if (immediateMode && shaIsNonZero(m_files[a])
            && m_files[a].sameContentAs(m_files[b])) {
            /*
             * Only complete duplicates of "directory direction has been determined" will be skipped and moved directly.
             * When there is no collection relationship, it is up to the user which one to keep - build the list normally.
             */
            if (!folderKeepDirFor(a, b).isEmpty()) {
                m_exactDupCandidates.append(qMakePair(a, b));
                continue;
            }
        }

        std::shared_ptr<PairInfo> pi = std::make_shared<PairInfo>();
        pi->idxA = a;
        pi->idxB = b;
        /*
         * clear file:A (the one in the compressed package) is always placed on the left.
         * The user's fixed expectation here is "the contents of the compressed package are on the left and the scatter image is on the right."
         * Deletions are almost always on the right side; random placement of A/B will cause remove to press the wrong side.
         */
        if (m_zipCompareMode && m_files[pi->idxA].compareSide != 0)
            std::swap(pi->idxA, pi->idxB);
        pi->pHashDistance = c.pDist;
        pi->dHashDistance = c.dDist;
        pi->orbMatchRatio = orbRes.inlierRatio;
        pi->orbInliers    = orbRes.inliers;
        m_pairs.push_back(pi);
    }

    /*
     * ===== A/B placement of a single similar picture pair (prompt word §6)=====
     * It only determines "who puts the A bit in this pair", it does not sort the picture pair list, and it does not generate any remove.
     * Prioritize the collection relationship (the collection is placed on the side A); otherwise press
     * Compression quality estimate > File size > Number of pixels > Path depth > Number of recursive images in the top-level directory it belongs to.
     */
    {
        bool folderMode = false;
        for (const FileEntry &fe : std::as_const(m_files)) {
            if (fe.internalMode == static_cast<int>(InternalDedup::AcrossTopDirs)) {
                folderMode = true;
                break;
            }
        }

        if (folderMode) {
            /*
             * ===== Directory-level quality priority (half-selected dynamic priority of cb_internal_x)======
             * Press "Repeat Pair" to accumulate wins and losses for each top-level directory:
             * +1 for each pair with higher quality; same quality vs. file size; same vs. pixel count.
             * The result is written into m_dirScore and used uniformly by preferFileAsA() ——
             * The positioning and "which side to completely repeat" must be the same set of judgments, otherwise A will be seen in the list on the left and
             * In fact, A was removed.
             */
            m_dirScore.clear();
            for (const auto &pi : std::as_const(m_pairs)) {
                if (!pi) continue;
                const int ia = pi->idxA, ib = pi->idxB;
                if (ia < 0 || ia >= (int)m_files.size() || ib < 0 || ib >= (int)m_files.size())
                    continue;
                const QString scoreDirA = topDirPathOfFile(ia);
                const QString scoreDirB = topDirPathOfFile(ib);
                if (scoreDirA.isEmpty() || scoreDirB.isEmpty() || scoreDirA == scoreDirB)
                    continue;

                const FileEntry &fa = m_files[ia];
                const FileEntry &fb = m_files[ib];
                int cmp = 0;
                if (fa.quality != fb.quality) {
                    cmp = (fa.quality > fb.quality) ? 1 : -1;
                } else if (fa.filesize != fb.filesize) {
                    cmp = (fa.filesize > fb.filesize) ? 1 : -1;
                } else {
                    const qint64 pa = qint64(fa.size.width()) * fa.size.height();
                    const qint64 pb = qint64(fb.size.width()) * fb.size.height();
                    if (pa != pb) cmp = (pa > pb) ? 1 : -1;
                }
                if (cmp > 0) ++m_dirScore[scoreDirA];
                else if (cmp < 0) ++m_dirScore[scoreDirB];
            }
            if (!m_dirScore.isEmpty()) {
                QStringList parts;
                for (auto it = m_dirScore.constBegin(); it != m_dirScore.constEnd(); ++it)
                    parts << QStringLiteral("%1=%2").arg(QFileInfo(it.key()).fileName()).arg(it.value());
                logDetail(QStringLiteral("[%1] Directory quality score (by duplicate pairs): %2")
                            .arg(nowStr(), parts.join(QStringLiteral(", "))));
            }

            m_dirImageCount.clear();
            for (int i = 0; i < (int)m_files.size(); ++i) {
                const QString d = topDirPathOfFile(i);
                if (!d.isEmpty()) ++m_dirImageCount[d];
            }

            int swapped = 0;
            for (const auto &pi : std::as_const(m_pairs)) {
                if (!pi) continue;
                const int ia = pi->idxA, ib = pi->idxB;
                if (ia < 0 || ia >= (int)m_files.size() || ib < 0 || ib >= (int)m_files.size())
                    continue;

                const QString keep = folderKeepDirFor(ia, ib);
                const bool aShouldKeep = keep.isEmpty()
                                             ? preferFileAsA(ia, ib)
                                             : (topDirPathOfFile(ia) == keep);
                if (!aShouldKeep) {
                    std::swap(pi->idxA, pi->idxB);
                    ++swapped;
                }
            }
            if (swapped)
                logDetail(QStringLiteral("[%1] Image pair placement: %2 Pair adjustment according to quality/collection direction A/B")
                            .arg(nowStr()).arg(swapped));
        }
    }

    /*
     * Initial sorting in the scanning phase (the second sorting is after pix diff is calculated, see sortPairsFromIndex).
     *
     * Half-select internal: The first button is "directory pair", which allows similar pictures between the same pair of directories to be connected together;
     * At this time, pix diff has not been counted yet. The group can only be ranked according to existing indicators such as pHash/dHash/ORB.
     * Normal mode: press A side file subscript (= scan order ≈ path order), the purpose is to make pix diff
     * The cache hit rate is higher (adjacent pair reuses the same batch of decoded files).
     */
    const bool folderModeForSort = isFolderCompareMode();
    /* Semi-selected mode: The order between groups is scored according to the "adequacy of the explanation of the subset side" (see foldergroup.h) */
    QHash<QString, qint64> groupRankForSort;
    if (folderModeForSort) {
        const auto stats = folderGroupStats();
        groupRankForSort.reserve(stats.size());
        for (auto it = stats.constBegin(); it != stats.constEnd(); ++it)
            groupRankForSort.insert(it.key(), it.value().rank());
    }
    auto cmpFilePath = [this, folderModeForSort, &groupRankForSort]
                       (const std::shared_ptr<PairInfo>& pa,
                        const std::shared_ptr<PairInfo>& pb) -> bool
    {
        /*
         * The decompression root directory on the clear file:A side is the first key (the pictures decompressed at the same time are connected together),
         * The group is arranged according to pHash / ORB / dHash (pix has not been counted yet).
         * At this time, folderModeForSort must be false - the two modes are mutually exclusive.
         */
        if (m_zipCompareMode) {
            auto rootOf = [this](const std::shared_ptr<PairInfo> &p) -> QString {
                if (!p || p->idxA < 0 || p->idxA >= (int)m_files.size())
                    return QString();
                return m_files[p->idxA].rootInputFolder.toLower();
            };
            const QString ka = rootOf(pa);
            const QString kb = rootOf(pb);
            if (ka != kb)
                return ka < kb;

            if (pa->pHashDistance != pb->pHashDistance)
                return pa->pHashDistance < pb->pHashDistance;
            if (pa->orbMatchRatio != pb->orbMatchRatio)
                return pa->orbMatchRatio > pb->orbMatchRatio;
            if (pa->dHashDistance != pb->dHashDistance)
                return pa->dHashDistance < pb->dHashDistance;
        }

        if (folderModeForSort) {
            const QString ka = pairDirSortKey(pa->idxA, pa->idxB);
            const QString kb = pairDirSortKey(pb->idxA, pb->idxB);
            if (ka != kb) {
                const qint64 sa = groupRankForSort.value(ka, 0);
                const qint64 sb = groupRankForSort.value(kb, 0);
                if (sa != sb)
                    return sa > sb;
                return ka < kb;
            }

            // Sort by existing indicators within the group: pHah (small = more like) -> ORB (large = more like) -> dHash (small = more like)
            // Note: pix diff doesn't count at the moment, don't read it here (all default values are 1.0, meaningless).
            if (pa->pHashDistance != pb->pHashDistance)
                return pa->pHashDistance < pb->pHashDistance;
            if (pa->orbMatchRatio != pb->orbMatchRatio)
                return pa->orbMatchRatio > pb->orbMatchRatio;
            if (pa->dHashDistance != pb->dHashDistance)
                return pa->dHashDistance < pb->dHashDistance;
        }

        int idxaA = pa->idxA;
        int idxbA = pb->idxA;
        if (idxaA != idxbA)
            return idxaA < idxbA;

        int idxaB = pa->idxB;
        int idxbB = pb->idxB;
        if (idxaB != idxbB)
            return idxaB < idxbB;
        return false;   // Exactly equivalent: the return value must be given, otherwise the comparator of std::sort is UB
    };
    std::sort(m_pairs.begin(), m_pairs.end(), cmpFilePath);
    if (folderModeForSort)
        logDetail(QStringLiteral("[%1] Picture pair sorting: Group by directory pair (%2 group)")
                    .arg(nowStr())
                    .arg([this]() {
                        QSet<QString> keys;
                        for (const auto &pi : std::as_const(m_pairs)) {
                            if (!pi) continue;
                            keys.insert(pairDirSortKey(pi->idxA, pi->idxB));
                        }
                        return keys.size();
                    }()));
    /*
     * Workload during the alignment phase: no more guessing when things get stuck.
     * orb The number of precise ratios × the average time consuming is the big part of "getting stuck after scanning";
     * "Geometric pre-screening skip" and "ORB exclusive hit" are used to determine whether this pre-screening has any damage recall
     * (Exclusive hits = pHash/dHash are not close, only ORB is right).
     */
    logDetail(QStringLiteral("[%1] Create pairs: %2 files -> %3 pairs of similar pictures (completely duplicate candidate %4 pairs);"
                           "Candidate pairs %5, ORB is more accurate than %6 times + multiplexed %7 times (stage time consumption %8ms, parallel),"
                           "Geometric prescreen skipped %9 times, ORB exclusively hit %10 pair")
                .arg(nowStr()).arg(nFiles).arg(m_pairs.size()).arg(m_exactDupCandidates.size())
                .arg(candTotal).arg(orbCompareCount).arg(orbCacheReuse).arg(orbCompareMs)
                .arg(orbSkippedByGeometry).arg(orbOnlyHits));
    logLine(QStringLiteral("[%1] Similar pairs: %2 file(s) -> %3 pair(s)")
                .arg(nowStr()).arg(nFiles).arg(m_pairs.size()));

}

bool ImageDeduplicateWindow::ensureMatCached(int fileIdx, int mode, int excludeA, int excludeB,
                                             cv::Mat *outMat)
{
    if (fileIdx < 0 || fileIdx >= (int)m_files.size()) return false;

    FileEntry &fe = m_files[fileIdx];

    // ---- 1) Table lookup (very short critical section): If both caches are not recognized, or if both caches are recognized and the matrix is indeed there, the conclusion can be made directly ----
    {
        std::lock_guard<std::mutex> lk_c(cacheMutex);
        if (findInCache(fileIdx)) {
            std::lock_guard<std::mutex> lkMat(fe.matMutex);
            if (fe.isMatLoaded) {
                // Take out the handle easily (mutually exclusive with elimination, see the explanation at the declaration)
                if (outMat) *outMat = fe.m_mat;
                return true;
            }
        }
    }

    /*
     * 2) Coming here means: neither cache table has it, or it is recorded in the table but the matrix has been released (state inconsistent).
     * When inconsistent, the subscript must be removed from the table, otherwise put will be skipped as "already in the cache" when registering next.
     * The new matrix will never be registered (it will have to be decoded again next time).
     *
     * Just pick this subscript: If you clear the entire pix LRU (16 slots) and release the matrix, each subsequent pair must
     * Re-decoding (approximately 1 second for a large image), the batch phase will run slower and slower.
     */
    {
        std::lock_guard<std::mutex> lk_c(cacheMutex);
        if (findInCache(fileIdx)) {
            cachedFileIndices.erase(fileIdx);
            cachedFileIndices_forPixCompute.erase(fileIdx);
            trackedPixCacheIndices.erase(fileIdx);
        }
    }

    /*
     * 3) Decoding.
     *
     * Only the file's own matMutex is held here, and cacheMutex is not held. Whole image decoding (32MP approx.
     * 1 second) If they are all in cacheMutex, prefetching, pixel calculation, and preloading will all be serialized. After disassembling
     * Decoding of different files can be done in parallel.
     *
     * It doesn’t matter if the same file is requested to be loaded by two threads at the same time: matMutex ensures that only the first one is actually decoded.
     * The second one comes in and sees isMatLoaded and skips it directly.
     */
    {
        std::lock_guard<std::mutex> lkMat(fe.matMutex);
        if (!fe.isMatLoaded) {
            if (!fe.loadMat()) return false;
        }
    }

    /*
     * 4) Register + get handle, the same critical section.
     *
     * Fetching the handle must be in the same lock as "registration": if it is done in two steps (first ensure returns, then the caller reads m_mat),
     * There is a window in the middle - other threads are inserting new files into LRU at this moment, and may just subscript this
     * Eliminate releaseMat, and the caller will read an empty matrix.
     * That empty matrix will cause pixel diff to fall into the "calculation failure" branch and be permanently recorded as ratio=1,
     * Display image prefetching will also directly abandon this pair (showing that the image never appears on the screen).
     */
    {
        std::lock_guard<std::mutex> lk_c(cacheMutex);
        if (mode == 0) {
            cachedFileIndices.insert(fileIdx);
        } else {
            putPixComputeCache(fileIdx, excludeA, excludeB);
        }

        std::lock_guard<std::mutex> lkMat(fe.matMutex);
        if (fe.m_mat.empty()) return false;   // Theoretically, it can't be reached. Defense: If you don't have a matrix, don't register it as "cached"
        if (outMat) *outMat = fe.m_mat;
    }
    return true;
}

void ImageDeduplicateWindow::putPixComputeCache(int fileIdx, int excludeA, int excludeB)
{
    std::optional<int> back = cachedFileIndices_forPixCompute.put(fileIdx, fileIdx);
    trackedPixCacheIndices.insert(fileIdx);

    // Process the subscript eliminated by LRU: it can only be released when it is indeed not in the preload cache and is not the A/B in use
    if (back.has_value()) {
        const int victim = back.value();
        trackedPixCacheIndices.erase(victim);
        /*
         * Cross-border protection: LRU is saved according to "file subscript". After data replacement (rescan), the old subscript may have exceeded
         * m_files range. Here m_files[victim] will directly assert abort under Debug STL,
         * So let’s stop it first – elimination is just cache optimization, giving up this time is completely harmless.
         */
        if (victim < 0 || victim >= (int)m_files.size())
            return;
        if (victim != excludeA && victim != excludeB &&
            cachedFileIndices.find(victim) == cachedFileIndices.end()) {
            std::lock_guard<std::mutex> lkVictim(m_files[victim].matMutex);
            if (m_files[victim].isMatLoaded)
                m_files[victim].releaseMat();
        }
    }
}

void ImageDeduplicateWindow::fileLoadMat(int fileIdx,int epoch){
    m_pixelThreadPool->start(new FunctionRunnable([fileIdx, this,epoch](){
        std::shared_lock<std::shared_mutex>lk(m_mutex);
        if (epoch != m_dataEpoch.load(std::memory_order_relaxed))
            return;
        // Note: Do not hold cacheMutex here - ensureMatCached manage the lock yourself,
        // The decoding section only holds the matMutex of the file, so that the preloading of multiple files can be truly parallel.
        ensureMatCached(fileIdx, 0);
    }));
}
void ImageDeduplicateWindow::fileUnloadMat(int fileIdx,int epoch){
    m_pixelThreadPool->start(new FunctionRunnable([fileIdx,this,epoch](){
        std::shared_lock<std::shared_mutex>lk(m_mutex);
        if (epoch != m_dataEpoch.load(std::memory_order_relaxed))
            return;
        // Cross-border protection: the old subscript may have expired after rescanning, do not let m_files[fileIdx] assert under Debug STL
        if (fileIdx < 0 || fileIdx >= (int)m_files.size())
            return;
        lock_guard<std::mutex>lk_c(cacheMutex);
        if (cachedFileIndices.find(fileIdx) == cachedFileIndices.end())
            return;   // It is not in the preload cache and will not be released here.

        lock_guard<std::mutex>lk_m(m_files[fileIdx].matMutex);
        // If it is still in LRU calculated by pix, keep it (it will still be used there)
        if (cachedFileIndices_forPixCompute.hasKey(fileIdx)) {
            cachedFileIndices.erase(fileIdx);
            return;
        }
        if(m_files[fileIdx].releaseMat())
            cachedFileIndices.erase(fileIdx);
    }));
}

void ImageDeduplicateWindow::syncFileCacheForWindowLocked(const std::unordered_set<int> &neededFileIndices, int epoch)
{
    // The caller must already hold cacheMutex (see the note in the declaration)
    std::vector<int> toLoad;
    std::vector<int> toUnload;

    for (int fileIdx : neededFileIndices) {
        if (cachedFileIndices.find(fileIdx) == cachedFileIndices.end()) {
            toLoad.push_back(fileIdx);
        }
    }

    for (int fileIdx : cachedFileIndices) {
        if (neededFileIndices.find(fileIdx) == neededFileIndices.end()) {
            toUnload.push_back(fileIdx);
        }
    }

    // fileLoadMat/fileUnloadMat only dispatches work to the thread pool (not decoded in this thread), so there is no problem in calling it in the lock.
    for (int fileIdx : toLoad) {
        fileLoadMat(fileIdx, epoch);
    }

    for (int fileIdx : toUnload) {
        fileUnloadMat(fileIdx, epoch);
    }
}
QVector<int> ImageDeduplicateWindow::collectPrefetchWindowPairs(int centerIndex) const
{
    /*
     * Prefetch window (the caller must already hold the shared lock of m_mutex).
     *
     * Deduplication is "processing the Pending picture pair sequentially backwards". Occasionally, click previous to look back at the last processed pair.
     * So the two directions must be asymmetric:
     * Forward: Only collect Pending (which will be processed soon) - using subscript +1 to collect is useless, because there are a bunch of them in the middle
     * The Invalid pair that has been processed will never hit the real next group to be processed;
     * Backward: Collect "non-Invalid" (may have been processed into Removed Skipped, click previous to open it in seconds).
     *
     * The files at both ends must still be on the disk (inDuplicate has been moved to the duplicate directory and cannot be displayed).
     */
    QVector<int> result;
    const int n = static_cast<int>(m_pairs.size());
    if (centerIndex < 0 || centerIndex >= n) return result;
    if (m_prefetchWindow <= 0) return result;

    result.reserve(m_prefetchWindow * 2 + 1);

    // Is the file still there and can it be read and displayed?
    auto fileUsable = [this](int fileIdx) -> bool {
        if (fileIdx < 0 || fileIdx >= (int)m_files.size()) return false;
        const FileEntry &fe = m_files[fileIdx];
        if (fe.currentPath.isEmpty()) return false;
        /*
         * Note: Just because inDuplicate does not mean it is unavailable!
         * The removed files were moved to <original directory>/duplicate/, and currentPath already points to the new location.
         * The file still exists and can still be read and displayed - this is exactly what "Click previous" looks back on what was just processed
         * Remove B That pair can be opened instantly.
         * Previously, if (fe.inDuplicate) return false was written here, which caused the cache to never be hit during playback.
         * We can only go all the way to find the earlier Pending pair.
         *
         * The same is true when there is a move operation in progress: the file is being moved, and both sides may not be on the disk at this moment.
         * But "it should be considered available" - let the prefetch try once as usual, and it can be read after the move.
         */
        if (hasPendingFileOp(fileIdx)) return true;
        return QFile::exists(fe.currentPath);
    };

    auto stateOf = [this](int pairIdx) {
        std::lock_guard<std::mutex> lkState(m_pairs[pairIdx]->stateMutex);
        return m_pairs[pairIdx]->state;
    };

    /*
     * A pair of images is worth prefetching as long as one side is readable:
     * - Pending is of course on both sides;
     * - The processed pair (RemovedA/B) has been moved to duplicate/,
     * But displayPair can still be displayed (the other side is normal, and the original file in duplicate can be read on the other side).
     * So use || instead of &&, otherwise the cache will never be hit when clicking previous to return to the just processed pair.
     */
    auto usablePair = [&](int pairIdx) -> bool {
        if (pairIdx < 0 || pairIdx >= n) return false;
        if (!m_pairs[pairIdx]) return false;
        return fileUsable(m_pairs[pairIdx]->idxA) || fileUsable(m_pairs[pairIdx]->idxB);
    };

    /*
     * Centerpair ranks itself at the front.
     *
     * The window must contain centerIndex itself, otherwise its own display image will not be there every time it jumps to a new image.
     * In the cache, displayPair can only be decoded synchronously in the UI thread + aligned with the original resolution, and the large image will be stuck for several hundred
     * milliseconds to seconds. Put the center pair first, prefetchDisplayWindow will distribute it first, next time
     * When you return to this pair, you can directly hit the cache.
     */
    if (usablePair(centerIndex))
        result.push_back(centerIndex);

    /*
     * Filter mode: The window takes neighbors in the order of the filtered list, rather than by subscript.
     * The pairs in the filtered set are scattered in m_pairs, and pressing fetch will prefetch irrelevant ones.
     * The next pair to be processed is not warmed up - the performance is "Loading pair N" on every page cut.
     */
    if (m_filter.active) {
        const int centerPos = filterMemberPos(centerIndex);
        if (centerPos >= 0) {
            for (int k = 1; k <= m_prefetchWindow; ++k) {
                const int fwd = centerPos + k;
                if (fwd < (int)m_filter.members.size()) {
                    const int pi = m_filter.members[fwd].pairIndex;
                    if (usablePair(pi)) result.push_back(pi);
                }
                const int bwd = centerPos - k;
                if (bwd >= 0) {
                    const int pi = m_filter.members[bwd].pairIndex;
                    if (usablePair(pi)) result.push_back(pi);
                }
            }
        }
        return result;
    }

    // Forward: Find the nearest m_prefetchWindow Pending pair
    int foundForward = 0;
    for (int i = centerIndex + 1; i < n && foundForward < m_prefetchWindow; ++i) {
        if (!usablePair(i)) continue;
        if (stateOf(i) != PairState::Pending) continue;
        result.push_back(i);
        ++foundForward;
    }

    // Backward: Find the nearest m_prefetchWindow non-Invalid pairs (including those that have been processed)
    int foundBackward = 0;
    for (int i = centerIndex - 1; i >= 0 && foundBackward < m_prefetchWindow; --i) {
        if (!usablePair(i)) continue;
        /*
         * Failure determination is used for pairs where pairLooksInvalid: is removed by jump but one side of the pair has been removed by another pair.
         * (Skipped + InvalidB) You should also not enter the prefetch window - its image will not appear.
         */
        {
            const auto &pf = m_pairs[i];
            if (!pf) continue;
            std::lock_guard<std::mutex> lkState(pf->stateMutex);
            if (pairLooksInvalid(pf->state, pf->invalidMask)) continue;
        }
        result.push_back(i);
        ++foundBackward;
    }

    return result;
}

std::vector<int> ImageDeduplicateWindow::collectPrefetchPairIndices(int centerIndex)
{
    // Now shares the same window rule with display graph prefetching, keeping the behavior consistent on both sides
    const QVector<int> windowPairs = collectPrefetchWindowPairs(centerIndex);
    std::vector<int> result;
    result.reserve(windowPairs.size());
    for (int idx : windowPairs)
        result.push_back(idx);
    return result;
}
void ImageDeduplicateWindow::displayPairByIndex(int index,int epoch,
                                                DuplicatePairListView::ScrollMode listScrollMode)
{
    // The caller may already hold m_mutex (for example, onWorkerScanFinished), which is locked on demand to avoid self-locking.
    IWD_WITH_MMUTEX_SHARED();

    /*
     * Cutting pictures is time-consuming and burying points.
     * The reasons for slow graph cutting are scattered in several sections (displaying whether the graph hits the cache, list reconstruction/scrolling, background prefetching and dispatching),
     * Just by looking at "[displayPair] directly hits the cache", you can't tell which section it is stuck in.
     * Here is segmented timing, and only a line is printed when the total time exceeds the threshold. Under normal circumstances, it is completely silent and has zero interference.
     */
    QElapsedTimer switchTimer;
    switchTimer.start();
    qint64 tDisplay = 0, tList = 0, tPrefetch = 0;

    std::shared_ptr<PairInfo> currentPair;
    {
        if (index < 0 || index >= (int)m_pairs.size()) {
            logLine("[ImageDeduplicateWindow::displayPairByIndex]:Out of Range", false, 3);
            return;
        }
        currentPair = m_pairs[index];
    }

    /*
     * ============ When the display image is not ready, do not cut currentIndex ============
     *
     * When the target image is not in the cache, do not cut currentIndex first, write down pending and let the background load;
     * After the loading is completed, applyDisplayImagesFromCache calls this function again to actually switch.
     * If you switch in advance, within a few hundred milliseconds of decoding the large image, the user will see the previous pair of images but press the new one pair
     * operation, the wrong file may be deleted.
     *
     * Bad pictures: I haven’t loaded them in 8 seconds, so I gave up this time and recorded index.
     * m_displayLoadFailedIndices; When the user switches to it again, it will be released directly (the display will be blank), and it will not be permanently stuck.
     */
    {
        QImage tmpA, tmpB;
        const bool ready = getDisplayCache(index, tmpA, tmpB);

        if (!ready && !m_displayLoadFailedIndices.contains(index)) {
            /*
             * First clear the last pair of remaining "waiting for screen" serial numbers, and set the switching mark simultaneously.
             *
             * If it is not clear, the corner mark redraw triggered by beginPairSwitchHint below will bring [previous pair]
             * The serial number is entered into paintEvent, while onDisplayImagePainted only compares the serial number——
             * A redraw unrelated to changing pictures is enough to clear "switching" and unlock the button.
             * At this time, the screen/sidebar is still the previous pair, m_currentIndex is not cut, and the user presses remove
             * What works is the invisible pair. Quickly double-click (especially the last pair that just showed "Loading/
             * It is very common for the serial number to remain when "cannot be displayed"), which is the root cause of "the protection does not take effect immediately".
             * Setting m_switchInfoPending makes the semantics of paths such as toggleAB consistent with "true switching".
             */
            m_awaitingPaintSerial = 0;
            m_switchInfoPending = true;
            m_pendingDisplayIndex = index;
            m_pendingDisplayEpoch = epoch;

            setWindowTitle(QStringLiteral("Loading pair %1 ...").arg(index));

            // Conveniently prefetch nearby ones to reduce the wait for subsequent switching
            prefetchDisplayWindow(collectDisplayWindowPairs(index), epoch);
            prepareDisplayPairAsync(index, epoch);

            /*
             * Strong tip: The sidebar is cleared + the seven operation buttons are grayed out.
             * Before the picture is on the screen, everything on the screen/in the sidebar belongs to the "previous pair", and any operation is possible
             * Acts on the wrong image - rather than asking the user to identify it, it is better not to click on it directly.
             */
            clearSideInfoForLoading();
            beginPairSwitchHint(index);
            setPairActionButtonsEnabled(false);

            /*
             * The same pair is only recorded once: during the waiting period, the user will re-take this path every time he presses a key, and no deduplication will be performed.
             * A large number of the same "waiting" logs will be flushed continuously.
             */
            if (m_displayNotReadyLoggedIndex != index) {
                m_displayNotReadyLoggedIndex = index;
                logDetail(QString("[%1] The display picture of pair %2 is not ready yet, and the switching is suspended (to avoid inconsistency between the picture and the operation object)")
                            .arg(nowStr()).arg(index));
            }

            QTimer::singleShot(8000, this, [this, index, epoch]() {
                if (epoch != m_dataEpoch) return;
                if (m_pendingDisplayIndex != index) return;

                m_pendingDisplayIndex = -1;
                m_pendingDisplayEpoch = -1;
                m_displayLoadFailedIndices.insert(index);

                /*
                 * It has not been loaded for 8 seconds: press "Loading of this pair of images failed", and directly switch to it to display blank.
                 *
                 * Cannot stay in the state of "previous pair of pictures + new sidebar + unlock button": the user will face
                 * The invisible pair presses remove. Here the decision-making power is returned to displayPair:
                 * failed mark trigger showPairImagesUnavailable(), clear the display area,
                 * The sidebar points to this pair and the corner mark reads "Image cannot be displayed."
                 *
                 * Be careful not to manually pick up the lock here and update the sidebar: displayPairByIndex will go through the complete process.
                 * (List selection, prefetching, file cache synchronization), if you copy half of it manually, it is easy to miss.
                 */
                logDetail(QString("[%1] pair %2 The display image is not loaded within 8 seconds. Process as loading failure (display blank) \n %3")
                            .arg(nowStr()).arg(index)
                            .arg(displayPairPathsForLog(index)), true, 3);
                /*
                 * If you don’t get currentIndexMutex:displayPairByIndex outside, you will get m_mutex inside.
                 * The background sorting thread is "m_mutex first and then currentIndexMutex" ——
                 * Taking it the other way around is lock order reversal. It writes m_currentIndex under the share m_mutex,
                 * The sort thread's exclusive lock has been blocked.
                 */
                displayPairByIndex(index, epoch);
            });
            return;
        }
    }

    m_pendingDisplayIndex = -1;
    m_pendingDisplayEpoch = -1;

    /*
     * ============ Before actual switching: "Lock + clear sidebar" ============
     *
     * Regardless of whether the display image hits the cache, the column/lock button must be cleared before switching. Reason:
     * · When the cache is hit, but the image is very large (32MP) or the user continuously switches pair at high speed, setPixmap + next time
     * The synthesis of paintEvent still takes tens to hundreds of milliseconds. During this time, the previous pair of pictures is on the screen;
     * · m_currentIndex now points to a new pair - the user presses a/d/s (or clicks the button) at this time,
     * What was deleted was the "invisible pair".
     * Therefore, as long as the switch occurs, the lock will be locked, and the unlock will be placed in onDisplayImagePainted (after the screen is actually displayed).
     * The sidebar information was also backfilled at that moment (filling it in now would be displayed along with the old image, which would be even more misleading).
     */
    if (index != m_currentIndex) {
        m_switchInfoPending = true;
        clearSideInfoForLoading();
        beginPairSwitchHint(index);
        setPairActionButtonsEnabled(false);
    }

    // First set the current subscript, displayPair depends on it to check the display image cache
    m_currentIndex = index;
    m_displayNotReadyLoggedIndex = -1;   // If the cut is successful once, the "not ready" log deduplication status will be reset.

    /*
     * Reset removes the sequence number of "last wait for screen display".
     *
     * It takes 3 seconds to determine whether a new picture has been submitted this time:
     * · displayPair hits the cache/clears it explicitly -> setPixmap returns the new serial number, which is not 0;
     * · Missed and still decoding in the background -> Keep 0 here, indicating that the control still has the previous pair of pixmap.
     * If you don't clear it first, the remaining old serial numbers will make Doudi mistakenly think that "it has been submitted" and continue to leave the previous pair on the screen.
     */
    m_awaitingPaintSerial = 0;

    displayPair(currentPair,epoch);
    tDisplay = switchTimer.elapsed();

    /*
     * Take the initiative to refresh the sidebar here.
     *
     * In the past, there were only two ways to fill in the sidebar: "Cut A/B" (toggleAB) and "pixdiff Finish" (notifyPixelDiffUpdated).
     * Therefore, when you switch to pair normally, the sidebar will always stop on the previous pair of numbers, and you have to click on the picture again to update -
     * The picture cutting itself is asynchronous. There is also a criterion in the pixdiff callback of "whether the current pair is this pair".
     * Late results will be discarded. Here, after the picture has been cut, refill it unconditionally.
     * The content is a pure FileEntry field and does not depend on whether the image has been decoded.
     */
    if (m_currentIndex >= 0 && m_currentIndex < (int)m_pairs.size()) {
        updateInfoPanelForPair(m_pairs[m_currentIndex], m_showingA);
    }

    /*
     * Unlock fallback: the normal path is onDisplayImagePainted, which fills
     * the sidebar and unlocks the buttons. If displayPair submitted no redraw
     * this time (the cache was just pruned and the background task has not
     * filled it yet), paint will never arrive and the sidebar stays empty while
     * buttons stay disabled. Force completion after 3 seconds.
     *
     * Check m_awaitingPaintSerial first: 0 means the widget still shows the
     * previous pair. In that state simply "show numbers and unlock" is the most
     * dangerous case (looking at one pair while operating another). Clear the
     * display area and mark this pair as "image unavailable" instead.
     */
    if (m_switchInfoPending) {
        QTimer::singleShot(3000, this, [this, index, epoch]() {
            if (epoch != m_dataEpoch) return;
            if (m_currentIndex != index) return;        // The user has switched elsewhere and handed it over to a new one.
            if (!m_switchInfoPending) return;           // The screen has been unlocked normally

            if (m_awaitingPaintSerial == 0) {
                /*
                 * No new images were submitted: the previous pair must still be on the screen.
                 *
                 * First distinguish between "still loading" or "failed":
                 * When the thread pool is queued or the disk is slow, if the screen is not displayed for more than 3 seconds, it does not mean that the image is broken.
                 * At this time, marking "picture cannot be displayed" will make people mistakenly think that it should be deleted.
                 * The prefetch task on the fly is still -> marked "Loading"; otherwise, it will really fail.
                 */
                bool stillLoading = false;
                {
                    std::lock_guard<std::mutex> lk(m_displayCacheMutex);
                    stillLoading = m_displayPrefetchInFlight.contains(index);
                }
                if (!stillLoading)
                    m_displayLoadFailedIndices.insert(index);

                showPairImagesUnavailable(index,
                    (stillLoading
                        ? QString("[%1] The display picture of pair %2 has not appeared on the screen within 3 seconds. The display area has been cleared first (the background is still loading)")
                              .arg(nowStr()).arg(index)
                        : QString("[%1] The display picture of pair %2 does not appear on the screen within 3 seconds, and the display area has been cleared (the previous pair is no longer displayed)")
                              .arg(nowStr()).arg(index))
                        + QStringLiteral("\n     ") + displayPairPathsForLog(index),
                    /*stillLoading=*/stillLoading);
                return;
            }

            /*
             * A new picture has been submitted (pixmap is already in the control), but paint has not come yet
             * (minimized/occluded/main thread busy). The content of the control is correct, and the sidebar is posted and unlocked as usual.
             */
            if (m_pendingInfoValid) {
                applyInfoFields(m_pendingInfo);
                m_pendingInfoValid = false;
            }
            m_switchInfoPending = false;
            setPairActionButtonsEnabled(true);
            logDetail(QString("[%1] The display diagram of pair %2 has not been drawn within 3 seconds and has been forced to end (this pair is already in the control)")
                        .arg(nowStr()).arg(index), true, 1);
        });
    }

    /*
     * Sync list selected.
     * listScrollMode = ScrollNever is used in the scenario where "the user clicked on the list":
     * The line he clicked is already in front of him, and there is no need (and should not) be reset to the scroll position.
     * The rest of the programmatic jumps remain ScrollAlways, but syncCurrentIndex internally only
     * It doesn't really scroll until it's out of sight.
     */
    syncPairListSelectionNoLock(listScrollMode);
    tList = switchTimer.elapsed() - tDisplay;

    /*
     * Prepare the aligned image in the background for pair in the "Display Image Sliding Window".
     * The window is here (m_mutex is already held) and then transferred in. m_mutex is no longer taken internally in prefetchDisplayWindow.
     * Avoid lock order reversal with the background sort thread.
     */
    {
        QVector<int> displayWindow = collectDisplayWindowPairs(index);
        prefetchDisplayWindow(displayWindow, epoch);

        /*
         * Bottom line: If the current pair does not display the image cache and does not enter the prefetch window,
         * (m_prefetchWindow<=0, or the window rules exclude it), fill it in separately.
         * displayPair is loaded asynchronously when it misses. If you don't make up for it this time, the screen will stay on the previous pair of pictures.
         * prepareDisplayPairAsync comes with in-flight deduplication, and repeated calls will not cause duplication of work.
         */
        QImage tmpA, tmpB;
        if (!getDisplayCache(index, tmpA, tmpB))
            prepareDisplayPairAsync(index, epoch);
    }
    tPrefetch = switchTimer.elapsed() - tDisplay - tList;

    // Intelligent collection: Up to m_prefetchWindow before and after the current item Pending pair
    std::vector<int> prefetchPairIndices = collectPrefetchPairIndices(index);

    // The currently displayed pair should also be retained to avoid it being cleared by mistake.
    std::unordered_set<int> keepPairSet;
    keepPairSet.insert(index);
    for (int idx : prefetchPairIndices) {
        keepPairSet.insert(idx);
    }

    // File index that needs to be preserved/preloaded
    std::unordered_set<int> neededFileIndices;
    {
        auto addPairFiles = [&](int pairIdx) {
            if (pairIdx < 0 || pairIdx >= (int)m_pairs.size()) return;
            const auto &pair = m_pairs[pairIdx];
            if (!pair) return;

            neededFileIndices.insert(pair->idxA);
            neededFileIndices.insert(pair->idxB);
        };

        // Currently pair must keep the file cache
        addPairFiles(index);

        // Nearby Pending pair is also included in the preload
        for (int pairIdx : prefetchPairIndices) {
            addPairFiles(pairIdx);
        }
    }

    // Only the Pending pair request for the newly entered window pixel diff is calculated
    for (int pairIdx : prefetchPairIndices) {
        std::shared_ptr<PairInfo> p;
        {
            if (pairIdx < 0 || pairIdx >= (int)m_pairs.size()) continue;
            p = m_pairs[pairIdx];
        }
        if (!p) continue;

        // collectPrefetchPairIndices has guaranteed that it is Pending + the file is valid
        requestComputePixelForPair(p,epoch);
    }

    // pair is currently displayed. You can also make a request to ensure that the current UI has pixel diff results.
    if (currentPair) {
        requestComputePixelForPair(currentPair,epoch);
    }

    /*
     * Synchronous loading of file cache: that is missing within the window, and release that is outside the window.
     *
     * [Performance] Here we used to directly use lock_guard(cacheMutex) to get the entire segment on the UI thread.
     * But cacheMutex will be held by ensureMatCached in the background for a long time - decode a 32MP(4626x7016)
     * It takes hundreds of milliseconds, and the entire period is locked. So "cutting" has to wait several hundred milliseconds (actual measurement 655ms)
     * It was purely spent waiting for this lock, which is where the "rest" in that line [Time spent cutting pictures] comes from.
     *
     * What this section does is just "compare two collections and then dispatch work to the thread pool" (the real loading/release is originally in the background),
     * There is no reason why it has to be done in the UI thread. So:
     * 1) First try_lock takes the fast path (usually the lock is idle, for more than ten microseconds at a time);
     * 2) If it cannot be grabbed, throw the entire section into the thread pool for processing. The UI thread will never wait.
     * At the same time, use m_fileCacheSyncSeq to number each cut: the old tasks queued in the queue are found to have updated synchronization.
     * Just skip it directly to avoid using an expired window set to uninstall the currently needed files.
     */
    {
        const int syncSeq = ++m_fileCacheSyncSeq;
        std::unique_lock<std::mutex> lkSync(cacheMutex, std::try_to_lock);
        if (lkSync.owns_lock()) {
            syncFileCacheForWindowLocked(neededFileIndices, epoch);
            lkSync.unlock();
        } else {
            QPointer<ImageDeduplicateWindow> self(this);
            m_pixelThreadPool->start(new FunctionRunnable([self, neededFileIndices, epoch, syncSeq]() {
                if (!self) return;
                if (syncSeq != self->m_fileCacheSyncSeq.load(std::memory_order_relaxed))
                    return;   // There is already an updated image synchronization queued up, but this time it is out of date.
                std::lock_guard<std::mutex> lk_c(self->cacheMutex);
                // There may be new cuts while you get the lock, please confirm again.
                if (syncSeq != self->m_fileCacheSyncSeq.load(std::memory_order_relaxed))
                    return;
                self->syncFileCacheForWindowLocked(neededFileIndices, epoch);
            }));
        }
    }

    /*
     * It takes time to cut the picture into segments (only type one line when it is slow, and it is silent normally).
     *
     * These segments should normally be single digit milliseconds - decoding/alignment/write caching are all in the background,
     * UI thread is not waiting for any lock. If this line appears, it means there is a new bottleneck:
     * display Large -> Display image cache query/screen loading slows down (normally should be <5ms)
     * list Large -> List selection/scrolling/rebuilding too slow
     * prefetch Large -> Lock contention when dispatching prefetch
     * The rest is large -> window cleaning + file cache synchronization (this path is already try_lock, and you should no longer wait for the lock)
     * Also note: the image itself is loaded in the background, and the time when the loading is completed is not here, but
     * "[displayPair] pair=N The background loading is completed and the screen has been displayed" line.
     */
    {
        const qint64 total = switchTimer.elapsed();
        if (total > 30) {
            qDebug() << QStringLiteral("[Picture cutting time] pair=%1 Total %2ms | Display %3ms List %4ms Prefetch and distribute %5ms and the rest %6ms")
                            .arg(index).arg(total)
                            .arg(tDisplay).arg(tList).arg(tPrefetch)
                            .arg(total - tDisplay - tList - tPrefetch);
        }
    }
}
int ImageDeduplicateWindow::findNextPending(int fromOrderIndex)
{
    /*
     * Filter mode: Overall findNextPending will jump outside the filtered collection, so it will only be found within the collection.
     * When there are no processable items in the collection, m_pairs.size() is returned, and the caller processes it as "No more"
     * (The screening phase will not go to showNoMorePairs, because the exit time is determined by the user’s click on finished).
     */
    if (m_filter.active) {
        int pos = filterMemberPos(fromOrderIndex >= 0 ? fromOrderIndex : m_currentIndex);
        if (pos < 0) pos = -1;
        const int next = nextActionableMember(pos, +1);
        if (next >= 0)
            return m_filter.members[next].pairIndex;
        return (int)m_pairs.size();
    }

    if (fromOrderIndex < 0 || fromOrderIndex >= (int)m_pairs.size())
        fromOrderIndex = m_currentIndex;

    // 1. Search first and backward
    for (int i = fromOrderIndex + 1; i < (int)m_pairs.size(); ++i) {
        std::lock_guard<std::mutex> lkState(m_pairs[i]->stateMutex);
        if (m_pairs[i]->state == PairState::Pending) {
            return i;
        }
    }

    // 2. If nothing is found backward, search forward again.
    for (int i = fromOrderIndex - 1; i >= 0; --i) {
        std::lock_guard<std::mutex> lkState(m_pairs[i]->stateMutex);
        if (m_pairs[i]->state == PairState::Pending) {
            return i;
        }
    }

    // 3. There is no Pending before and after, return m_pairs.size() (out-of-bounds position)
    return (int)m_pairs.size();
}

/* ==================================================================
 * Single pair action "wait for the plate to drop before moving forward" (see holdAdvanceUntilFileOpsSettle)
 * ================================================================== */

int ImageDeduplicateWindow::pairIndexOf(const std::shared_ptr<PairInfo> &pair) const
{
    if (!pair) return -1;
    for (int i = 0; i < (int)m_pairs.size(); ++i) {
        if (m_pairs[i] == pair) return i;
    }
    return -1;
}

bool ImageDeduplicateWindow::holdAdvanceUntilFileOpsSettle(const std::shared_ptr<PairInfo> &pair)
{
    /*
     * This pair indeed puts rename into the queue (the count is added to enqueueFileOp).
     * Yes -> Suspend progress and wait for handleFileOpResult to finish; No -> The caller still advances immediately.
     */
    if (!pair) return false;
    if (m_pairFileOpsInFlight.value(pair.get(), 0) <= 0) return false;
    m_awaitFileOpPair = pair;
    return true;
}

void ImageDeduplicateWindow::advanceToNextPendingIfOn(const std::shared_ptr<PairInfo> &pair)
{
    /*
     * The placement was successful, and now you are allowed to move forward.
     *
     * Here is another confirmation that "the user is still stuck on this pair": while waiting, he may have clicked on other lines in the list.
     * Or press previous. In that case, you shouldn't use one success to drag him to the next Pending——
     * It only clears the pending flag (the caller has cleared it) and does nothing.
     *
     * The caller (handleFileOpResult) does not hold the lock, so here you can get it yourself according to the standard lock sequence:
     * m_mutex (shared) -> currentIndexMutex.
     */
    if (!pair) return;

    std::shared_lock<std::shared_mutex> lk(m_mutex);
    MMutexScope mScope(g_iwdMMutexDepth);
    std::lock_guard<std::mutex> lkIndex(currentIndexMutex);

    if (m_currentIndex < 0 || m_currentIndex >= (int)m_pairs.size()) return;
    if (m_pairs[m_currentIndex] != pair) return;

    const int nextIndex = findNextPending();
    if (nextIndex >= 0 && nextIndex < (int)m_pairs.size()) {
        displayPairByIndex(nextIndex, m_dataEpoch);
        logDetail(QString("[%1] Successful placement, advance to pair %2").arg(nowStr()).arg(nextIndex));
    } else {
        showNoMorePairs();
    }
}

/* ==================================================================
 * Progress bar (two layers)
 * ================================================================== */

void ImageDeduplicateWindow::applyProgressValue(const QString &state, int done, int total)
{
    if (!ui.progressBar) return;

    /*
     * Only the range and value are changed here, not unpolish/polish.
     * Each time setValue and unpolish+polish will trigger the rectification style recalculation, one picture at a time will drag the event loop.
     * The result is that "the progress bar only seems to jump when the entire folder is scanned."
     * The color matching is only brushed once when switching stages (see setProgressPhaseScanning / setProgressPhasePixelDiff).
     */
    if (total > 0) {
        if (ui.progressBar->maximum() != total)
            ui.progressBar->setRange(0, total);
        ui.progressBar->setValue(qBound(0, done, total));
    } else {
        if (ui.progressBar->maximum() != 100)
            ui.progressBar->setRange(0, 100);
        ui.progressBar->setValue(qBound(0, done, 100));
    }
    Q_UNUSED(state);
}

void ImageDeduplicateWindow::setProgressPhaseScanning()
{
    m_pixDiffDoneCount.store(0);
    m_pixDiffExpectedCount.store(0);
    // Defense: If the previous round was interrupted in the "frozen/batch" state due to an exception, the new round must start from the billable state.
    m_pixDiffProgressFrozen.store(false);
    m_pixDiffBulkPhase.store(false);
    m_pixDiffPhaseStarted = false;

    if (!ui.progressBar) return;
    m_progressState.store(0);

    // Remove the attributes of pix_diff -> QSS restore the first layer of color (green chunk + transparent background)
    ui.progressBar->setProperty("state", QVariant());
    ui.progressBar->setRange(0, 100);
    ui.progressBar->setValue(0);
    ui.progressBar->style()->unpolish(ui.progressBar);
    ui.progressBar->style()->polish(ui.progressBar);
    ui.progressBar->update();
}

void ImageDeduplicateWindow::setProgressPhasePixelDiff()
{
    if (!ui.progressBar) return;
    m_progressState.store(1);

    // Mark the pix_diff_caculating attribute: the background turns green, chunk turns yellow-green (second layer)
    // The denominator starts from 0 and will grow with the "number of accepted tasks" (range will be updated simultaneously in applyProgressValue)
    const int total = std::max(1, m_pixDiffExpectedCount.load());
    ui.progressBar->setProperty("state", "pix_diff_caculating");
    ui.progressBar->setRange(0, total);
    ui.progressBar->setValue(qBound(0, m_pixDiffDoneCount.load(), total));
    ui.progressBar->style()->unpolish(ui.progressBar);
    ui.progressBar->style()->polish(ui.progressBar);
    ui.progressBar->update();
}

void ImageDeduplicateWindow::requestProgressRefresh(bool scanning, int done, int total)
{
    const int newState = scanning ? 0 : 1;

    // Stage switching: do a complete style refresh immediately
    if (m_progressState.load() != newState) {
        if (QThread::currentThread() != this->thread()) {
            QMetaObject::invokeMethod(this, [this, scanning, done, total]() {
                if (scanning) setProgressPhaseScanning();
                else          setProgressPhasePixelDiff();
                applyProgressValue(QString(), done, total);
            }, Qt::QueuedConnection);
        } else {
            if (scanning) setProgressPhaseScanning();
            else          setProgressPhasePixelDiff();
            applyProgressValue(QString(), done, total);
        }
        return;
    }

    if (QThread::currentThread() != this->thread()) {
        /*
         * Background thread reports frequently: only records the "latest progress value" and delivers at most one refresh event.
         * In this way, the event queue will not be filled with thousands of refresh events, and the UI thread will not be busy processing the backlog -
         * The progress bar can really follow you one by one.
         */
        m_progressDone.store(done, std::memory_order_relaxed);
        m_progressTotal.store(total, std::memory_order_relaxed);

        bool expected = false;
        if (m_progressRefreshScheduled.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel)) {
            QMetaObject::invokeMethod(this, [this]() {
                m_progressRefreshScheduled.store(false, std::memory_order_release);
                applyProgressValue(QString(),
                                   m_progressDone.load(std::memory_order_relaxed),
                                   m_progressTotal.load(std::memory_order_relaxed));
            }, Qt::QueuedConnection);
        }
        return;
    }

    applyProgressValue(QString(), done, total);
}

/* ==================================================================
 * DuplicatePairListView support
 * ================================================================== */

/* Pack PairInfo + file information at both ends into a snapshot to be displayed in the list */
static DuplicatePairItem buildPairListItem(int pairIndex,
                                           const std::shared_ptr<PairInfo> &p,
                                           const std::vector<FileEntry> &files)
{
    DuplicatePairItem item;
    item.pairIndex = pairIndex;
    if (!p) return item;

    item.idxA = p->idxA;
    item.idxB = p->idxB;
    item.pHashDistance = p->pHashDistance;
    item.dHashDistance = p->dHashDistance;
    item.orbMatchRatio = p->orbMatchRatio;
    item.pixelDiffComputed = p->pixelRatioComputed;
    item.pixelDiffRatio = p->pixelDiffRatio;
    item.state = static_cast<int>(p->state);
    item.removedMask = int(p->removedMask);
    item.invalidMask = int(p->invalidMask);

    if (p->idxA >= 0 && p->idxA < (int)files.size()) {
        const FileEntry &a = files[p->idxA];
        item.pathA = a.currentPath;
        item.rootA = a.rootInputFolder;
        item.sizeA = a.size;
        item.filesizeA = a.filesize;
        item.formatA = a.format;
        item.qualityA = a.quality;
        /*
         * List rows are divided using pure DQT. Visual indicators are only available through integer decoding, and thousands of lines line by line are unacceptable;
         * To see the exact comparison, click on that pair, pair info will be recalculated using the current det.
         */
        item.qualityRankA = qualityRank(a);
        item.inDuplicateA = a.inDuplicate;
        /*
         * Thumbnails are brought directly from FileEntry.
         *
         * The loaded thumbnail must be retained: each rebuildPairList (status change, single-click processing
         * The entire table will be rebuilt) If you clear the thumbnail, the preview will return the file name placeholder, and you need to wait for the view to be re-registered.
         * Lazy loading and another round of requests before recovery. QImage copies are reference counted and cost almost zero.
         */
        item.thumbA = a.thumbnail;
    }
    if (p->idxB >= 0 && p->idxB < (int)files.size()) {
        const FileEntry &b = files[p->idxB];
        item.pathB = b.currentPath;
        item.rootB = b.rootInputFolder;
        item.sizeB = b.size;
        item.filesizeB = b.filesize;
        item.formatB = b.format;
        item.qualityB = b.quality;
        item.qualityRankB = qualityRank(b);
        item.inDuplicateB = b.inDuplicate;
        item.thumbB = b.thumbnail;
    }
    return item;
}

void ImageDeduplicateWindow::rebuildPairList()
{
    if (!m_pairList) return;

    QVector<DuplicatePairItem> items;

    /*
     * Filter mode: The list only displays those pairs in the filtered collection.
     * Row -> pairIndex is the hash map (runForPairIndex) in the model, so what is stuffed here is
     * There is no need to change the real m_pairs subscript or updatePairRow/refreshPairListRow.
     */
    if (m_filter.active && !m_filter.members.empty()) {
        items.reserve((int)m_filter.members.size());
        for (const FilterMember &fm : m_filter.members) {
            const int i = fm.pairIndex;
            if (i < 0 || i >= (int)m_pairs.size() || !m_pairs[i]) continue;
            std::lock_guard<std::mutex> lkState(m_pairs[i]->stateMutex);
            DuplicatePairItem item = buildPairListItem(i, m_pairs[i], m_files);
            item.filterAnchor = fm.anchorFile;
            items.push_back(item);
        }
        m_pairList->setPairs(items);
        return;
    }

    items.reserve(static_cast<int>(m_pairs.size()));
    for (int i = 0; i < (int)m_pairs.size(); ++i) {
        const std::shared_ptr<PairInfo> &p = m_pairs[i];
        if (!p) {
            /*
             * The theory doesn't get here (buildPairsFromFiles is only valid for push and pair).
             * You cannot skip it even if you encounter it - skipping will cause the line number of items to be misaligned with the subscript of m_pairs.
             * After that, all updatePairRow(pairIndex) will be flushed to other lines.
             * Stuff an empty placeholder, and keep the line numbers corresponding one-to-one.
             */
            DuplicatePairItem placeholder;
            placeholder.pairIndex = i;
            items.push_back(placeholder);
            continue;
        }
        std::lock_guard<std::mutex> lkState(p->stateMutex);
        items.push_back(buildPairListItem(i, p, m_files));
    }
    m_pairList->setPairs(items);
}

void ImageDeduplicateWindow::syncPairListSelectionNoLock(DuplicatePairListView::ScrollMode scrollMode)
{
    if (!m_pairList) return;

    const int index = m_currentIndex;
    const int pairCount = static_cast<int>(m_pairs.size());

    m_suppressListActivation = true;
    m_pairList->syncCurrentIndex(index, pairCount, scrollMode);
    m_suppressListActivation = false;
}

void ImageDeduplicateWindow::syncPairListSelection(DuplicatePairListView::ScrollMode scrollMode)
{
    if (!m_pairList) return;
    std::lock_guard<std::mutex> lk(currentIndexMutex);
    syncPairListSelectionNoLock(scrollMode);
}

void ImageDeduplicateWindow::finalizePairStateChange(DuplicatePairListView::ScrollMode scrollMode)
{
    /*
     * Unified ending after a state change (the caller already holds m_mutex and currentIndexMutex).
     *
     * The entire table must be rebuilt, not just the row being operated on:
     * Removing A/B will change other pair that reference the same file to InvalidA/InvalidB.
     * It will also write invalidCauseForA/B (click on the Invalid item to jump to the "trouble" pair).
     * If you only brush one row, these rows will still be Pending in the model, and the performance will be:
     * - The status still shows Pending;
     * - Clicking it will not trigger invalidPairActivated (the view determines which signal to send based on state in the model);
     * - previous That pair also looks like Pending in retrospect.
     * The number of pair is in the thousands, and the cost of rebuilding the entire table can be ignored, in exchange for consistency.
     */
    rebuildPairList();
    // rebuildPairList -> setPairs will reset the selection to row 0, where the selection must be synchronized back to the real
    // m_currentIndex, otherwise the list will "jump back to the currently displayed pair pair" after batch operation.
    syncPairListSelectionNoLock(scrollMode);
    // After the model reset, explicitly redraw the entire list to prevent the already drawn rows from not being refreshed.
    if (m_pairList && m_pairList->viewport())
        m_pairList->viewport()->update();
}

void ImageDeduplicateWindow::finalizePairStateChangeRows(const QVector<int> &rows,
                                                         DuplicatePairListView::ScrollMode scrollMode)
{
    /*
     * Row-level closing: only refresh "the rows actually changed by this action".
     *
     * The difference from finalizePairStateChange() is only in the refresh range - the semantic ending (synchronized selection,
     * Redraw the view) exactly the same. Single-key operations go this route, since remove and A/B usually only affect
     * "This pair + the few pairs that reference the same file"; the entire table reconstruction in the session of 35000 pairs is O (N),
     * Each click requires rearranging the model and discarding all loaded thumbnails, which shouldn't happen when clicking a button.
     */
    QVector<int> uniq = rows;
    std::sort(uniq.begin(), uniq.end());
    uniq.erase(std::unique(uniq.begin(), uniq.end()), uniq.end());

    for (int i : std::as_const(uniq))
        refreshPairListRow(i);

    syncPairListSelectionNoLock(scrollMode);
    if (m_pairList && m_pairList->viewport())
        m_pairList->viewport()->update();
}

void ImageDeduplicateWindow::advanceToNextPendingAfterBatch()
{
    /*
     * Called after batch operation (right-click batch/one-click automatic deduplication).
     *
     * The previous state was: the pair pointed to by m_currentIndex may have been processed in batches as well.
     * (It itself is within the selected range, or its A/B was removed by other pair and became Invalid).
     * The old code only does finalizePairStateChange(), and the list will re-select/display this pair.
     * What the user sees is still a pair of images that have been processed - they must manually click again (even the one that is no longer valid)
     * Operation) to advance to the next pair, the experience is terrible.
     *
     * Here is a unified judgment: if the current pair is no longer Pending, jump directly to the next Pending.
     */
    const int pairCount = static_cast<int>(m_pairs.size());

    bool currentStillPending = false;
    if (m_currentIndex >= 0 && m_currentIndex < pairCount) {
        std::lock_guard<std::mutex> lkState(m_pairs[m_currentIndex]->stateMutex);
        currentStillPending = (m_pairs[m_currentIndex]->state == PairState::Pending);
    }

    if (currentStillPending) {
        // The current pair has not been processed yet: keep it still, just synchronize the selection/scroll in place
        syncPairListSelectionNoLock(DuplicatePairListView::ScrollAlways);
        return;
    }

    const int nextIndex = findNextPending();
    if (nextIndex >= 0 && nextIndex < pairCount) {
        displayPairByIndex(nextIndex, m_dataEpoch);
    } else {
        showNoMorePairs();
    }
}

void ImageDeduplicateWindow::refreshPairListRow(int pairIndex)
{
    /*
     * Only refresh one row (called after the button/shortcut key has processed a single pair).
     * The caller may already hold m_mutex, so the transport guard is locked on demand.
     */
    if (!m_pairList) return;
    if (pairIndex < 0 || pairIndex >= (int)m_pairs.size()) return;

    DuplicatePairItem item;
    {
        IWD_WITH_MMUTEX_SHARED();
        std::lock_guard<std::mutex> lkState(m_pairs[pairIndex]->stateMutex);
        item = buildPairListItem(pairIndex, m_pairs[pairIndex], m_files);
    }

    m_pairList->updatePairRow(pairIndex, item.state, item.removedMask, item.invalidMask,
                              item.pixelDiffComputed, item.pixelDiffRatio);
    m_pairList->updatePairRowMetrics(pairIndex, item.pHashDistance,
                                     item.dHashDistance, item.orbMatchRatio);
}

QString ImageDeduplicateWindow::pairRootFolder(int fileIdx) const
{
    if (fileIdx < 0 || fileIdx >= (int)m_files.size()) return QString();
    return m_files[fileIdx].rootInputFolder;
}

int ImageDeduplicateWindow::findInvalidCausePair(int pairIndex, bool preferA)
{
    if (pairIndex < 0 || pairIndex >= (int)m_pairs.size()) return -1;

    std::lock_guard<std::mutex> lkState(m_pairs[pairIndex]->stateMutex);
    const int causeA = m_pairs[pairIndex]->invalidCauseForA - 1;   // What is saved is index+1
    const int causeB = m_pairs[pairIndex]->invalidCauseForB - 1;

    auto valid = [this](int idx) {
        return idx >= 0 && idx < (int)m_pairs.size();
    };

    if (preferA) {
        if (valid(causeA)) return causeA;
        if (valid(causeB)) return causeB;
    } else {
        if (valid(causeB)) return causeB;
        if (valid(causeA)) return causeA;
    }
    return -1;
}

void ImageDeduplicateWindow::loadPairListThumbnails(const QVector<int> &pairIndices)
{
    if (!m_pairList || pairIndices.isEmpty()) return;

    /*
     * The thumbnails are uniformly placed in FileEntry::thumbnail (the only source), and do not save another copy in PairInfo.
     * Judgment order:
     * 1) There is already a legal thumbnail in FileEntry -> push it directly to the list without reading the disk;
     * 2) None -> Read disk to generate, and write back to FileEntry (when other pair references the same picture, it will hit directly next time).
     */
    QVector<int> pairIdxList;   // pair to be filled in
    QVector<int> fileIdxA;      // -1 means using the existing thumbnails in FileEntry without reading the disk.
    QVector<int> fileIdxB;
    /*
     * At the same time, note which two pictures are in the pair when requesting.
     * Thumbnails are generated asynchronously and may be rearranged during this period (the pixel difference will be sort after calculation).
     * At that time, pairIndex already points to another pair - without verification, the thumbnail of A will be pasted to the row of B.
     * What it shows is that "the preview image and the image pair after clicking are completely different from the same pair."
     */
    QVector<int> expectIdxA;
    QVector<int> expectIdxB;

    {
        std::shared_lock<std::shared_mutex> lk(m_mutex);
        for (int pairIndex : pairIndices) {
            if (pairIndex < 0 || pairIndex >= (int)m_pairs.size()) continue;
            int idxA = -1, idxB = -1;
            {
                std::lock_guard<std::mutex> lkState(m_pairs[pairIndex]->stateMutex);
                idxA = m_pairs[pairIndex]->idxA;
                idxB = m_pairs[pairIndex]->idxB;
            }

            auto decide = [this](int fileIdx) -> int {
                if (fileIdx < 0 || fileIdx >= (int)m_files.size()) return -1;
                const FileEntry &fe = m_files[fileIdx];
                const bool hasThumb = !fe.thumbnail.isNull() &&
                                      fe.thumbnail.width()  <= dedup::kThumbnailMaxSize &&
                                      fe.thumbnail.height() <= dedup::kThumbnailMaxSize;
                return hasThumb ? -1 : fileIdx;   // -1 = Thumbnail already exists, no need to read it
            };

            pairIdxList.push_back(pairIndex);
            fileIdxA.push_back(decide(idxA));
            fileIdxB.push_back(decide(idxB));
            expectIdxA.push_back(idxA);
            expectIdxB.push_back(idxB);
        }
    }

    if (pairIdxList.isEmpty()) return;

    // ===== 1) Thumbnails that already have thumbnails are pushed directly to the list without waiting for asynchronous =====
    {
        std::shared_lock<std::shared_mutex> lk(m_mutex);
        for (int i = 0; i < pairIdxList.size(); ++i) {
            const int pairIndex = pairIdxList[i];
            // Verify that the composition of this pair has not changed (discard it after rearrangement)
            {
                if (pairIndex < 0 || pairIndex >= (int)m_pairs.size()) continue;
                std::lock_guard<std::mutex> lkState(m_pairs[pairIndex]->stateMutex);
                if (m_pairs[pairIndex]->idxA != expectIdxA[i] ||
                    m_pairs[pairIndex]->idxB != expectIdxB[i])
                    continue;
            }
            if (fileIdxA[i] < 0) {
                const int idx = expectIdxA[i];
                if (idx >= 0 && idx < (int)m_files.size())
                    m_pairList->setThumbnail(pairIndex, true, m_files[idx].thumbnail);
            }
            if (fileIdxB[i] < 0) {
                const int idx = expectIdxB[i];
                if (idx >= 0 && idx < (int)m_files.size())
                    m_pairList->setThumbnail(pairIndex, false, m_files[idx].thumbnail);
            }
        }
    }

    // ===== 2) Remaining disk reading and generation =====
    QStringList pathsA, pathsB;
    {
        std::shared_lock<std::shared_mutex> lk(m_mutex);
        for (int i = 0; i < pairIdxList.size(); ++i) {
            if (fileIdxA[i] >= 0) pathsA.push_back(m_files[fileIdxA[i]].currentPath);
            if (fileIdxB[i] >= 0) pathsB.push_back(m_files[fileIdxB[i]].currentPath);
        }
    }
    if (pathsA.isEmpty() && pathsB.isEmpty()) return;

    QPointer<ImageDeduplicateWindow> self(this);
    QtConcurrent::run([self, pairIdxList, fileIdxA, fileIdxB, expectIdxA, expectIdxB,
                       pathsA, pathsB]() {
        if (!self) return;

        QVector<QImage> imagesA;
        imagesA.reserve(pathsA.size());
        for (const QString &path : pathsA)
            imagesA.push_back(dedup::makeThumbnailFromFile(path, dedup::kThumbnailMaxSize));

        QVector<QImage> imagesB;
        imagesB.reserve(pathsB.size());
        for (const QString &path : pathsB)
            imagesB.push_back(dedup::makeThumbnailFromFile(path, dedup::kThumbnailMaxSize));

        QTimer::singleShot(0, self, [self, pairIdxList, fileIdxA, fileIdxB,
                                     expectIdxA, expectIdxB, imagesA, imagesB]() {
            if (!self) return;
            std::shared_lock<std::shared_mutex> lk(self->m_mutex);

            int ai = 0, bi = 0;
            for (int i = 0; i < pairIdxList.size(); ++i) {
                const int pairIndex = pairIdxList[i];

                /*
                 * Key: Verify that this pair is still the original pair before delivery.
                 * Rearrangement may have occurred during this period (pixel differences will be reordered after calculation), then pairIndex
                 * I have already pointed to another picture, but when I paste it again, the "preview image is misplaced".
                 */
                {
                    if (pairIndex < 0 || pairIndex >= (int)self->m_pairs.size()) {
                        if (fileIdxA[i] >= 0) ++ai;
                        if (fileIdxB[i] >= 0) ++bi;
                        continue;
                    }
                    std::lock_guard<std::mutex> lkState(self->m_pairs[pairIndex]->stateMutex);
                    if (self->m_pairs[pairIndex]->idxA != expectIdxA[i] ||
                        self->m_pairs[pairIndex]->idxB != expectIdxB[i]) {
                        if (fileIdxA[i] >= 0) ++ai;
                        if (fileIdxB[i] >= 0) ++bi;
                        continue;   // Already replaced, discard these two thumbnails
                    }
                }

                if (fileIdxA[i] >= 0 && ai < imagesA.size()) {
                    const int fileIdx = expectIdxA[i];
                    if (fileIdx >= 0 && fileIdx < (int)self->m_files.size()) {
                        self->m_files[fileIdx].thumbnail = imagesA[ai];
                        if (self->m_pairList)
                            self->m_pairList->setThumbnail(pairIndex, true, imagesA[ai]);
                    }
                    ++ai;
                }
                if (fileIdxB[i] >= 0 && bi < imagesB.size()) {
                    const int fileIdx = expectIdxB[i];
                    if (fileIdx >= 0 && fileIdx < (int)self->m_files.size()) {
                        self->m_files[fileIdx].thumbnail = imagesB[bi];
                        if (self->m_pairList)
                            self->m_pairList->setThumbnail(pairIndex, false, imagesB[bi]);
                    }
                    ++bi;
                }
            }
        });
    });
}

bool ImageDeduplicateWindow::restorePairToPending(std::shared_ptr<PairInfo> pairptr)
{
    if (!pairptr) return false;

    const bool hasA = (pairptr->idxA >= 0 && pairptr->idxA < (int)m_files.size());
    const bool hasB = (pairptr->idxB >= 0 && pairptr->idxB < (int)m_files.size());

    std::lock_guard<std::mutex> lkState(pairptr->stateMutex);

    /*
     * "Restore to Pending" consists of two things:
     * 1) Undo the deletion made by [this pair] (ownRemovalBits: for valid pair state, invalid pair for removedMask);
     * 2) If there is no deleted picture of this pair, just erase the mark Skipped (see the branch with own == 0 below).
     *
     * Article 1 cannot make decisions for other pairs: restoring a purely failed pair here is equivalent to restoring the remove of the offending pair.
     * Undo both (the file is returned to its original position, the brother pair is changed to Pending again), but that pair still reads RemovedA/B.
     *
     * The composite state (RemovedA + InvalidB) returns to InvalidB: after recovery
     * A was deleted by this pair and moved back; B was deleted by another pair and remains unchanged, but this pair no longer "deletes A".
     */
    const quint8 own = ownRemovalBits(pairptr->state, pairptr->removedMask);
    if (own == 0) {
        /*
         * There are no deleted pictures from this pair - but here we have to break them down into three situations.
         *
         * The skipped pair has never deleted any files, and only needs to erase the Skipped mark when restoring, no disk operations are required;
         * If the entire category is rejected, the pair of Skipped can no longer be changed back to Pending.
         *
         * 1) Pending: is originally to be processed and has nothing to do, so it is counted as a success (do not count it as a failure in the batch);
         * 2) Skipped: cancels the skip mark -> invalidMask is 0, which is Pending,
         * Otherwise, it is "one side was indeed removed by another pair" and ends up as the corresponding Invalid* (don't pretend to be Pending);
         * 3) Invalid* (and none of the pairs were deleted): This was caused by other pairs and became invalid.
         * Restoring here is equivalent to taking the decision for the pair that caused the accident (the files will be moved back, and the brother pair will be reset to Pending,
         * The person who caused the accident also wrote Removed*), continuing to refuse and give directions.
         */
        if (pairptr->state == PairState::Pending)
            return true;

        if (pairptr->state == PairState::Skipped) {
            pairptr->state = invalidStateFromMask(pairptr->invalidMask);
            pairptr->removedMask = 0;
            logDetail(QStringLiteral("[%1] The skipped pair has been restored (ending status %2; no files need to be moved back)")
                        .arg(nowStr(), QString::fromUtf8(pairStateName(pairptr->state))), true);
            return true;
        }

        const int causeA = pairptr->invalidCauseForA - 1;
        const int causeB = pairptr->invalidCauseForB - 1;
        const int cause = (causeA >= 0) ? causeA : causeB;
        logDetail(QStringLiteral("[%1] Refuse to restore the invalid pair to Pending (it does not have the deleted pictures of this pair,"
                               "It failed due to being implicated by other pairs); please go to pair %2 to modify it.")
                    .arg(nowStr()).arg(cause >= 0 ? QString::number(cause)
                                                  : QStringLiteral("(unknown)")), true);
        return false;
    }

    /*
     * Only the deleted side of the pair is restored.
     *
     * optimisticState passes -1: [Do not] roll back the status of this pair when a recovery fails -
     * Only one of the two files in a pair may fail to be restored, and rolling back to "processed" is even less practical;
     * Leave it as is so users can see it and decide what to do with it.
     * Failed file-level rollbacks and "Invalid flags for other pair" are responsible for handleFileOpResult.
     */
    if (hasA && (own & SideBitA)) {
        const int idx = pairptr->idxA;
        if (restoreFromDuplicate(idx, pairptr))
            markRelatedPairsValidState(m_files[idx], pairptr, true);
    }
    if (hasB && (own & SideBitB)) {
        const int idx = pairptr->idxB;
        if (restoreFromDuplicate(idx, pairptr))
            markRelatedPairsValidState(m_files[idx], pairptr, true);
    }

    /*
     * The final state is determined by "which side is the other deleted pair", aligned with invalidMask:
     * invalidMask == 0 -> really return to Pending;
     * Otherwise -> Still Invalid* (B is still not there, this pair is still inoperable).
     * invalidCause is retained. Click it to jump back to the pair that caused the accident.
     */
    pairptr->removedMask = 0;
    pairptr->state = invalidStateFromMask(pairptr->invalidMask);
    return true;
}

void ImageDeduplicateWindow::restoreRemovedSide(int pairIndex, bool sideA)
{
    if (blockedByFolderDecision(QStringLiteral("Restore side")))
        return;

    std::shared_lock<std::shared_mutex> lk(m_mutex);
    MMutexScope mScope(g_iwdMMutexDepth);
    std::lock_guard<std::mutex> lkIndex(currentIndexMutex);

    if (pairIndex < 0 || pairIndex >= (int)m_pairs.size())
        return;
    std::shared_ptr<PairInfo> p = m_pairs[pairIndex];
    if (!p) return;

    const quint8 bit = sideA ? SideBitA : SideBitB;
    bool ok = false;
    QString failWhy;
    {
        std::lock_guard<std::mutex> lkState(p->stateMutex);
        const quint8 own = ownRemovalBits(p->state, p->removedMask);
        if (!(own & bit)) {
            failWhy = sideA ? QStringLiteral("A was not removed by this pair")
                            : QStringLiteral("B was not removed by this pair");
        } else {
            const int idx = sideA ? p->idxA : p->idxB;
            if (idx < 0 || idx >= (int)m_files.size()) {
                failWhy = QStringLiteral("Invalid picture index");
            } else {
                bool fileOk = true;
                if (m_files[idx].inDuplicate)
                    fileOk = restoreFromDuplicate(idx, p);
                if (!fileOk) {
                    failWhy = QStringLiteral("Failed to move the picture back from duplicate");
                } else {
                    markRelatedPairsValidState(m_files[idx], p, true);
                    const quint8 rest = quint8(own & ~bit);
                    if (isInvalidPairState(p->state)) {
                        /* Still invalid because of the other side; only clear this side's own-removal bit */
                        p->removedMask = rest;
                    } else {
                        p->removedMask = 0;
                        if (rest == 0)             p->state = PairState::Pending;
                        else if (rest == SideBitA) p->state = PairState::RemovedA;
                        else if (rest == SideBitB) p->state = PairState::RemovedB;
                        else                       p->state = PairState::RemovedBoth;
                    }
                    ++p->decisionSeq;
                    ok = true;
                }
            }
        }
    }

    if (!ok) {
        createFloatingLabel(this, failWhy);
        logDetail(QStringLiteral("[%1] Restore %2 failed for pair %3: %4")
                      .arg(nowStr(), sideA ? QStringLiteral("A") : QStringLiteral("B"))
                      .arg(pairIndex).arg(failWhy), true, 3);
        return;
    }

    /*
     * Restoring a file flips sibling pairs referencing it back from Invalid to valid
     * (markRelatedPairsValidState above), so rebuild the whole table like the other
     * multi-row state changes.
     */
    finalizePairStateChange(DuplicatePairListView::ScrollNever);
    dedupenv::playSound(DedupSound::SingleAction);
    createFloatingLabel(this, sideA ? QStringLiteral("Restored A") : QStringLiteral("Restored B"));
    logLine(QStringLiteral("[%1] Restore %2: pair %3")
                .arg(nowStr(), sideA ? QStringLiteral("A") : QStringLiteral("B")).arg(pairIndex));
    if (m_currentIndex == pairIndex)
        displayPairByIndex(pairIndex, m_dataEpoch, DuplicatePairListView::ScrollNever);
}

void ImageDeduplicateWindow::applyBatchAction(const QVector<int> &pairIndices,
                                              ActionRecord::Type type)
{
    if (blockedByFolderDecision(QStringLiteral("Batch operations")))
        return;
    if (m_filter.active) {
        // The batch will extend beyond the filter list, conflicting with the semantics of "only sort these pairs"
        createFloatingLabel(this, QStringLiteral("Batch operations cannot be used in filtering state"));
        logDetail(QStringLiteral("[%1] Ignore batch operations in filtering state").arg(nowStr()));
        return;
    }

    QVector<int> ordered = pairIndices;
    std::sort(ordered.begin(), ordered.end());

    int applied = 0;
    int skippedInvalid = 0;
    for (int pairIndex : std::as_const(ordered)) {
        if (pairIndex < 0 || pairIndex >= (int)m_pairs.size()) continue;

        std::shared_ptr<PairInfo> p;
        {
            std::shared_lock<std::shared_mutex> lk(m_mutex);
            if (pairIndex >= (int)m_pairs.size()) continue;
            p = m_pairs[pairIndex];
        }
        if (!p) continue;

        // Note: The previous processing may have changed this pair into Invalid (or back to Pending).
        // Therefore, each one must be re-judged before application and processed in sequence.
        bool invalid = false;
        bool sideAlive = false;   // Invalid pair: Is the side to be deleted this time still there?
        bool removable = false;   // Should we perform the "only delete one side" action this round?
        {
            std::lock_guard<std::mutex> lkState(p->stateMutex);
            /*
             * Use pairLooksInvalid instead of isInvalidPairState:
             * Skipped / Removed* It is also possible that "one side has been removed by another pair" (invalidMask).
             */
            invalid = pairLooksInvalid(p->state, p->invalidMask);

            int fileIdx = -1;
            if (type == ActionRecord::RemoveA)      { fileIdx = p->idxA; removable = true; }
            else if (type == ActionRecord::RemoveB) { fileIdx = p->idxB; removable = true; }
            if (fileIdx >= 0 && fileIdx < (int)m_files.size()) {
                sideAlive = !m_files[fileIdx].inDuplicate
                            && !m_files[fileIdx].currentPath.isEmpty();
            }
        }

        if (invalid) {
            /*
             * Failure does not mean "can't do anything".
             * · remove A/B: Deleting [the side that is still alive] is an independent decision and is recorded as a composite state
             * (InvalidB + RemovedA). The side to be deleted is not skipped until it is gone.
             * · Restoring to Pending: will only undo the deleted pictures, and it is up to restorePairToPending to make its own judgment;
             * None of this pair has been deleted -> it will return false, included in skipped.
             * · remove both / jump: rejected (will encounter the side that has been processed by others).
             */
            if (removable) {
                bool ok = false;
                {
                    std::lock_guard<std::mutex> lkState(p->stateMutex);
                    const bool targetA = (type == ActionRecord::RemoveA);
                    const int keepIdx = targetA ? p->idxB : p->idxA;
                    const quint8 keepBit = targetA ? SideBitB : SideBitA;
                    const quint8 targetBit = targetA ? SideBitA : SideBitB;

                    /*
                     * When changing the batch to unilateral deletion, first delete "the side of the pair that has been deleted but is to be retained this time"
                     * Move back into place. Otherwise, the classic batch chain will get stuck in the zombie complex state:
                     * A-B and A-C share A; first on the two pairs remove B,
                     * Then batch remove A -> B-C becomes RemovedB + InvalidA,
                     * By that time A is no longer there, the old logic is directly skip, and B will always stay in duplicate.
                     *
                     * Only move the side of "this pair I deleted"; that side of invalidMask is other pairs
                     * Those who delete cannot make decisions for other pairs.
                     */
                    bool restoredKeep = false;
                    if (keepIdx >= 0 && keepIdx < (int)m_files.size()
                        && (ownRemovalBits(p->state, p->removedMask) & keepBit)
                        && !(p->invalidMask & keepBit)) {
                        if (restoreFromDuplicate(keepIdx, p)) {
                            markRelatedPairsValidState(m_files[keepIdx], p, true);
                            restoredKeep = true;

                            /*
                             * Status closing:
                             * · Invalid status/own of Skipped removal in removedMask,
                             * Only clear the bits on the reserved side (Invalid Display status by pressing the remaining
                             * invalidMask converges, Skipped itself remains);
                             * · Removed state own removal in state, converge according to the remaining bits;
                             * When 0 is left, press invalidMask to return to the corresponding Invalid state.
                             */
                            p->invalidMask = quint8(p->invalidMask & ~keepBit);
                            if (targetA) p->invalidCauseForB = 0;
                            else         p->invalidCauseForA = 0;

                            if (p->state == PairState::Skipped
                                || isInvalidPairState(p->state)) {
                                p->removedMask = quint8(p->removedMask & ~keepBit);
                                if (isInvalidPairState(p->state))
                                    p->state = invalidStateFromMask(p->invalidMask);
                            } else {
                                const quint8 rest =
                                    quint8(ownRemovalBits(p->state, p->removedMask)
                                           & ~keepBit);
                                if ((rest & (SideBitA | SideBitB))
                                        == (SideBitA | SideBitB))
                                    p->state = PairState::RemovedBoth;
                                else if (rest & targetBit)
                                    p->state = targetA ? PairState::RemovedA
                                                       : PairState::RemovedB;
                                else if (rest & keepBit)
                                    p->state = targetA ? PairState::RemovedB
                                                       : PairState::RemovedA;
                                else
                                    p->state = invalidStateFromMask(p->invalidMask);
                                p->removedMask = 0;
                            }

                            logDetail(QStringLiteral("[%1] Batch modification: restore the reserved side first %2 (pair %3)")
                                        .arg(nowStr(),
                                             QDir::toNativeSeparators(
                                                 m_files[keepIdx].currentPath),
                                             QString::number(pairIndex)),
                                    true);
                        }
                    }

                    if (sideAlive) {
                        ok = removeSideOfPair(p, targetA);
                    } else if (restoredKeep) {
                        /*
                         * The target side is not there to begin with (common: it has just been disabled by the previous pair in the same batch),
                         * But the reserved side has been moved back according to this intention - this step is success.
                         * We can no longer follow the old logic of skip into "doing nothing".
                         */
                        ok = true;
                    }
                }
                if (ok) ++applied;
                else    ++skippedInvalid;
                continue;
            }
            if (type == ActionRecord::None) {
                if (restorePairToPending(p)) ++applied;
                else                         ++skippedInvalid;
                continue;
            }
            ++skippedInvalid;
            continue;
        }

        if (type == ActionRecord::None) {
            if (!restorePairToPending(p))
                continue;
        } else {
            std::lock_guard<std::mutex> lkState(p->stateMutex);
            applyActionToPair(p, type);
        }
        ++applied;
    }

    // The status change of pair in the front will affect the Invalid status of pair in the back. Refresh it as a whole.
    // During batch operations, use ScrollNever: to determine the scroll position to advanceToNextPendingAfterBatch below,
    // This prevents the whole table reconstruction + synchronization selection from dragging the list that the user has been scrolling for a long time back to the original pair.
    /*
     * The prompt tone for batch operation (bubble pop): is obviously different from the single pair pop.
     * As soon as the user hears it, he will know that "the click just now was done according to the selection, not just the pair on the screen."
     * If a pair is not processed (all are skipped) and the sound does not sound - that means the idea has not been implemented, and "success" feedback should not be given.
     */
    if (applied > 0)
        dedupenv::playSound(DedupSound::BatchAction);
    {
        std::shared_lock<std::shared_mutex> lk(m_mutex);
        /*
         * Register "This thread already holds m_mutex": below finalizePairStateChange /
         * advanceToNextPendingAfterBatch -> displayPairByIndex -> displayPair
         * Internally, IWD_WITH_MMUTEX_SHARED() will be used. If you don't register, they will think they don't hold the lock.
         * Obtain the shared lock again when the shared lock is already held - although reentrancy of the shared lock on SRWLock is usually feasible,
         * But once a certain path is changed to exclusive, it will directly deadlock, so it is blocked with depth markers.
         */
        MMutexScope mScope(g_iwdMMutexDepth);
        std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
        finalizePairStateChange(DuplicatePairListView::ScrollNever);
        // If the currently displayed pair is also processed in batches, go directly to the next Pending,
        // Instead of leaving a pair of processed images on the screen for the user to "click again to leave".
        advanceToNextPendingAfterBatch();
    }

    logLine(QStringLiteral("[%1] Batch: %2/%3 pair(s) processed")
                .arg(nowStr()).arg(applied).arg(ordered.size()), true);
    if (skippedInvalid > 0) {
        logLine(QStringLiteral("[%1] Batch operation skips %2 pairs (the side to be deleted is no longer there,"
                               "Or if there is no deleted image in the invalid pair, it can be undone)")
                    .arg(nowStr()).arg(skippedInvalid), true);
    }
}

/* ==================================================================
 * Display image cache (sliding window)
 * ================================================================== */

bool ImageDeduplicateWindow::getDisplayCache(int pairIndex, QImage &outA, QImage &outB)
{
    IWD_WITH_MMUTEX_SHARED();

    {
        std::lock_guard<std::mutex> lk(m_displayCacheMutex);
        if (!m_displayCacheIndex.contains(pairIndex))
            return false;
    }

    // The display image exists in PairInfo, directly get displayPairA / displayPairB
    if (pairIndex < 0 || pairIndex >= (int)m_pairs.size()) return false;
    const auto &p = m_pairs[pairIndex];
    if (!p) return false;

    std::lock_guard<std::mutex> lkState(p->stateMutex);
    if (!p->displayPairReady) return false;

    outA = p->displayPairA;
    outB = p->displayPairB;
    return !outA.isNull() || !outB.isNull();
}

void ImageDeduplicateWindow::putDisplayCache(int pairIndex, const QImage &imgA, const QImage &imgB)
{
    if (imgA.isNull() && imgB.isNull()) return;

    IWD_WITH_MMUTEX_SHARED();

    if (pairIndex < 0 || pairIndex >= (int)m_pairs.size()) return;
    const auto &p = m_pairs[pairIndex];
    if (!p) return;

    {
        std::lock_guard<std::mutex> lkState(p->stateMutex);
        p->displayPairA = imgA;
        p->displayPairB = imgB;
        p->displayPairReady = true;
    }
    {
        std::lock_guard<std::mutex> lkCache(m_displayCacheMutex);
        m_displayCacheIndex.insert(pairIndex, true);
    }
}

bool ImageDeduplicateWindow::markDisplayPrefetchInFlight(int pairIndex)
{
    if (pairIndex < 0) return false;
    std::lock_guard<std::mutex> lk(m_displayCacheMutex);

    // Monotonic clock: Even if the system time is changed, it will not affect the judgment of "how long you have been flying"
    const qint64 now = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now().time_since_epoch()).count();
    auto it = m_displayPrefetchInFlight.find(pairIndex);
    if (it != m_displayPrefetchInFlight.end()) {
        /*
         * "Flying" marks that have not expired within 20 seconds will be treated as stale marks.
         *
         * A normal pair of pictures (even 56MP) only takes about 2 seconds; more than 20 seconds can only be:
         * · An accident occurred in the thread where the task is located, and guard did not run;
         * · The subscript has been rearranged, the task is marked according to the old subscript, and the new subscript remains here.
         * If you continue to trust the mark in these two situations, this pair will never be distributed and never appear on the screen.
         * I would rather decode it one more time than freeze the picture.
         */
        if (now - it.value() < kDisplayPrefetchStaleMs)
            return false;   // There are really people doing it
        qDebug() << QStringLiteral("[prefetchDisplay] in-flight tag of pair=%1 already exists %2ms, it is regarded as stale and redistributed")
                        .arg(pairIndex).arg(now - it.value());
    }

    m_displayPrefetchInFlight.insert(pairIndex, now);
    return true;
}

void ImageDeduplicateWindow::clearDisplayPrefetchInFlight(int pairIndex)
{
    std::lock_guard<std::mutex> lk(m_displayCacheMutex);
    m_displayPrefetchInFlight.remove(pairIndex);
}

void ImageDeduplicateWindow::pruneDisplayCache(const QSet<int> &keepPairs)
{
    // First collect the subscripts to be eliminated (only hold your own lock), and then clear the pictures in PairInfo
    QVector<int> evicted;
    {
        std::lock_guard<std::mutex> lk(m_displayCacheMutex);
        for (auto it = m_displayCacheIndex.begin(); it != m_displayCacheIndex.end(); ) {
            if (!keepPairs.contains(it.key())) {
                evicted.push_back(it.key());
                it = m_displayCacheIndex.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (evicted.isEmpty()) return;

    IWD_WITH_MMUTEX_SHARED();

    for (int pairIndex : std::as_const(evicted)) {
        if (pairIndex < 0 || pairIndex >= (int)m_pairs.size()) continue;
        const auto &p = m_pairs[pairIndex];
        if (!p) continue;
        std::lock_guard<std::mutex> lkState(p->stateMutex);
        p->displayPairA = QImage();   // Reference is cleared -> pixel is released immediately
        p->displayPairB = QImage();
        p->displayPairReady = false;
    }
}

void ImageDeduplicateWindow::clearDisplayPairImagesLocked()
{
    /*
     * Only move the display image in PairInfo, do not touch m_mutex ——
     * The caller must already hold m_mutex (either shared or exclusive).
     * The reason why this function is removed: clearState() is called when load() already holds the m_mutex exclusive lock.
     * If you go inside to get m_mutex again, it will lock itself.
     */
    for (auto &p : m_pairs) {
        if (!p) continue;
        std::lock_guard<std::mutex> lkState(p->stateMutex);
        p->displayPairA = QImage();   // Reference is cleared -> pixel is released immediately
        p->displayPairB = QImage();
        p->displayPairReady = false;
    }
}

void ImageDeduplicateWindow::clearDisplayCache()
{
    IWD_WITH_MMUTEX_SHARED();
    clearDisplayPairImagesLocked();

    std::lock_guard<std::mutex> lkCache(m_displayCacheMutex);
    m_displayCacheIndex.clear();
    /*
     * Note: [Do not] clear m_displayPrefetchInFlight here.
     * Those marks are removed by their respective background tasks at the end (RAII guard);
     * Forcibly clearing them will invalidate the protection of "repeated distribution of the same pair".
     * When the data generation is changed (epoch), the background task will give up and remove the mark on its own.
     */
}

QVector<int> ImageDeduplicateWindow::collectDisplayWindowPairs(int centerIndex) const
{
    // The display cache and pixel diff prefetch share the same set of window rules (forward Pending / backward non-Invalid)
    return collectPrefetchWindowPairs(centerIndex);
}

void ImageDeduplicateWindow::prefetchDisplayWindow(const QVector<int> &windowPairs, int epoch)
{
    /*
     * Note: This function does not obtain m_mutex, nor does it obtain currentIndexMutex.
     * (The caller may be holding currentIndexMutex, and the background sort thread will be holding m_mutex, etc. currentIndexMutex,
     * Getting m_mutex here is lock order reversal -> deadlock. )
     *
     * 1) First crop the cache according to the window, and release the ones outside the window immediately;
     * 2) Skip cached data within the window;
     * 3) The rest is handed over to the background thread: read the original image -> align the original resolution -> transfer to QImage -> stuff into the cache.
     * In the background task, I will take m_mutex for snapshot/verification, and the lock sequence is m_mutex -> cacheMutex, which is consistent with other places.
     */
    QSet<int> keep;
    keep.reserve(windowPairs.size());
    for (int idx : std::as_const(windowPairs))
        keep.insert(idx);
    pruneDisplayCache(keep);

    // Find the ones that haven’t been cached yet
    QVector<int> need;
    for (int idx : std::as_const(windowPairs)) {
        QImage a, b;
        if (!getDisplayCache(idx, a, b))
            need.push_back(idx);
    }
    if (need.isEmpty()) return;

    /*
     * Each pair task is thrown into the global pool, allowing multiple cores to work at the same time - it turns out to be a serial for loop,
     * If there are 5 pairs in the window, the 5 large pictures will be decoded and aligned in sequence, which together means "it will take several seconds to cut through".
     * Decoding/alignment are all read-only m_mat of respective FileEntry and do not interfere with each other. cv::Mat reference counting is thread-safe.
     * The write cache is protected by putDisplayCache's own lock, the order does not matter.
     *
     * Each pair is registered with the in-flight tag: the same pair will not be distributed repeatedly (prefetch may be triggered repeatedly).
     */
    for (int pairIndex : std::as_const(need)) {
        prepareDisplayPairAsync(pairIndex, epoch);
    }
}

void ImageDeduplicateWindow::prepareDisplayPairAsync(int pairIndex, int epoch)
{
    // The window is being destroyed: don't throw any more tasks into the pool (see the description of m_tearingDown in destruction)
    if (m_tearingDown.load()) return;

    QPointer<ImageDeduplicateWindow> self(this);

    // Already in the prefetch queue: when the background is completed, it will return to UI to change the image without having to send it repeatedly.
    if (!markDisplayPrefetchInFlight(pairIndex))
        return;

    /*
     * Distributed to the window's own m_prefetchPool (not the global pool): waitForDone can only take care of it during destruction.
     * The pool is a sub-object of this, and its life cycle covers the entire window; only QPointer is still recognized in the task body.
     * If the window disappears first, it will not be dereferenced.
     */
    QtConcurrent::run(m_prefetchPool, [self, pairIndex, epoch]() {
        QElapsedTimer taskTimer;
        taskTimer.start();

        // No matter which road you take return, clear the in-flight mark when you leave.
        struct InFlightGuard {
            QPointer<ImageDeduplicateWindow> w;
            int idx;
            ~InFlightGuard() { if (w) w->clearDisplayPrefetchInFlight(idx); }
        } guard{self, pairIndex};
        if (!self) return;
        if (epoch != self->m_dataEpoch) return;

        int idxA = -1, idxB = -1;
        QString pathA, pathB;
        {
            std::shared_lock<std::shared_mutex> lk(self->m_mutex);
            if (pairIndex < 0 || pairIndex >= (int)self->m_pairs.size()) return;
            const auto &p = self->m_pairs[pairIndex];
            if (!p) return;
            idxA = p->idxA;
            idxB = p->idxB;
            // The path is only used for failure logs (locating "which picture cannot be opened"), make a copy in the lock
            if (idxA >= 0 && idxA < (int)self->m_files.size())
                pathA = self->m_files[idxA].currentPath;
            if (idxB >= 0 && idxB < (int)self->m_files.size())
                pathB = self->m_files[idxB].currentPath;
        }
        if (idxA < 0 || idxB < 0) return;

        /*
         * Report failure.
         *
         * In the past, all failed branches here were silent. On the return: interface, you could only see "The picture never appears on the screen."
         * Then wait for the 8 second timeout to guess. Now put the reasons (which side, path, file exists, decoding/alignment/
         * Which step of the conversion failed) brings back the UI thread, and ends it uniformly with onDisplayPairLoadFailed ——
         * When the display area needs to be cleared, the display area is cleared, and when the log needs to be recorded, the log is recorded.
         */
        auto reportFailure = [self, pairIndex, epoch, &taskTimer](const QString &why) {
            if (!self) return;
            qDebug().noquote() << QStringLiteral("[prefetchDisplay] pair=%1 failed (time consuming %2ms): %3")
                                      .arg(pairIndex).arg(taskTimer.elapsed()).arg(why);
            QMetaObject::invokeMethod(self, [self, pairIndex, epoch, why]() {
                if (!self) return;
                self->onDisplayPairLoadFailed(pairIndex, epoch, why);
            }, Qt::QueuedConnection);
        };

        auto describeFile = [](int idx, const QString &path) -> QString {
            if (path.isEmpty())
                return QStringLiteral("idx=%1 (path is empty)").arg(idx);
            return QStringLiteral("%1(idx=%2, %3)")
                .arg(path).arg(idx)
                .arg(QFile::exists(path) ? QStringLiteral("exist") : QStringLiteral("File does not exist"));
        };

        cv::Mat a, b, aAl, bAl;
        try {
            {
                /*
                 * Only hold m_mutex (required for container stability of m_files), [do not] hold cacheMutex:
                 * ensureMatCached manages the lock by itself and decodes the section that only occupies the file matMutex ——
                 * The decoding of this pair and the decoding of other pair can be truly parallel, no longer queuing each other.
                 *
                 * The handle must be handed over by ensureMatCached in the lock (outMat), and cannot be read again after ensure
                 * m_files[].m_mat - There is a window in the middle: other threads may just eliminate this subscript from LRU and replace it
                 * releaseMat, here you will get an empty matrix and then give up directly, which means "the picture never appears on the screen".
                 */
                std::shared_lock<std::shared_mutex> lk(self->m_mutex);
                const bool okA = self->ensureMatCached(idxA, 1, idxA, idxB, &a);
                const bool okB = self->ensureMatCached(idxB, 1, idxA, idxB, &b);
                if (!okA || !okB) {
                    /*
                     * It is normal that the file cannot be read while it is being moved (auto remove / restore is asynchronous).
                     * It is not a "bad picture": after moving handleFileOpResult, pending/ will be sent to the current pair once.
                     * Failure must not be reported here - otherwise the interface will immediately mark this pair as "The picture cannot be displayed",
                     * And it can actually be opened normally after 200ms.
                     */
                    if (self->hasPendingFileOp(idxA) || self->hasPendingFileOp(idxB)) {
                        qDebug() << QStringLiteral("[prefetchDisplay] pair=%1 There are files being moved. Please try again after the move is completed.")
                                        .arg(pairIndex);
                        return;
                    }
                    reportFailure(QStringLiteral("pair %1 Picture decoding failed: A=%2 [%3], B=%4 [%5]")
                                      .arg(pairIndex)
                                      .arg(describeFile(idxA, pathA),
                                           okA ? QStringLiteral("ok") : QStringLiteral("Decoding failed"))
                                      .arg(describeFile(idxB, pathB),
                                           okB ? QStringLiteral("ok") : QStringLiteral("Decoding failed")));
                    return;
                }
            }
            if (a.empty() || b.empty()) {
                reportFailure(QStringLiteral("pair %1 The image matrix is empty (cache race condition): A %2x%3, B %4x%5")
                                  .arg(pairIndex).arg(a.cols).arg(a.rows)
                                  .arg(b.cols).arg(b.rows));
                return;
            }

            // Native resolution alignment: small upscaling to large size, no downsampling
            self->makeAlignedPair(a, b, aAl, bAl);
            if (aAl.empty() || bAl.empty()) {
                reportFailure(QStringLiteral("pair %1 Alignment failed: A %2x%3 ch=%4 -> %5x%6,"
                                             "B %7x%8 ch=%9 -> %10x%11")
                                  .arg(pairIndex)
                                  .arg(a.cols).arg(a.rows).arg(a.channels())
                                  .arg(aAl.cols).arg(aAl.rows)
                                  .arg(b.cols).arg(b.rows).arg(b.channels())
                                  .arg(bAl.cols).arg(bAl.rows));
                return;
            }

            /*
             * Convert to QImage for display.
             * Opaque pictures will move Format_RGB32 - Actual measurement 12.6MP Next QPixmap::fromImage
             * From 24~29ms to 0ms (no format conversion required), the checkerboard pattern is no longer used when drawing.
             * Real pictures with transparent pixels still retain RGBA, and the look and feel remains unchanged.
             * This conversion is in the background thread and does not occupy UI.
             */
            QImage imgA = cvMatToDisplayQImage(aAl);
            QImage imgB = cvMatToDisplayQImage(bAl);
            if (imgA.isNull() || imgB.isNull()) {
                reportFailure(QStringLiteral("pair %1 Display conversion failed: A %2x%3 ch=%4 depth=%5 -> %6,"
                                             "B %7x%8 ch=%9 depth=%10 -> %11")
                                  .arg(pairIndex)
                                  .arg(aAl.cols).arg(aAl.rows).arg(aAl.channels()).arg(aAl.depth())
                                  .arg(imgA.isNull() ? QStringLiteral("null") : QStringLiteral("ok"))
                                  .arg(bAl.cols).arg(bAl.rows).arg(bAl.channels()).arg(bAl.depth())
                                  .arg(imgB.isNull() ? QStringLiteral("null") : QStringLiteral("ok")));
                return;
            }

            if (!self) return;

            // Confirm again before writing to the cache: sorting may have occurred during the period, and the pair corresponding to the subscript has changed.
            {
                std::shared_lock<std::shared_mutex> lk(self->m_mutex);
                if (epoch != self->m_dataEpoch) return;
                if (pairIndex < 0 || pairIndex >= (int)self->m_pairs.size()) return;
                const auto &p = self->m_pairs[pairIndex];
                if (!p || p->idxA != idxA || p->idxB != idxB) return;  // Already replaced, discarded
            }
            self->putDisplayCache(pairIndex, imgA, imgB);
            qDebug() << QStringLiteral("[prefetchDisplay] pair=%1 Completed, time consuming %2ms (A:%3x%4 B:%5x%6)")
                            .arg(pairIndex).arg(taskTimer.elapsed())
                            .arg(imgA.width()).arg(imgA.height())
                            .arg(imgB.width()).arg(imgB.height());

            /*
             * Return to UI thread to change the picture.
             *
             * This step is the key to "not getting stuck even if you miss": displayPair returns directly when it misses,
             * The previous pair of pictures will remain on the screen, and the new pictures will be replaced from here when ready.
             * It is delivered to the UI thread for execution through the queue, so there is no problem with the thread affinity of drawing.
             * When pairIndex no longer corresponds to the current display item, applyDisplayImagesFromCache will be discarded by itself.
             */
            QMetaObject::invokeMethod(self, [self, pairIndex, epoch]() {
                if (!self) return;
                self->applyDisplayImagesFromCache(pairIndex, epoch);
            }, Qt::QueuedConnection);
        } catch (const std::exception &e) {
            // The failure of a single image does not affect other prefetch, but the interface must be informed (otherwise it will be "the picture never appears on the screen")
            reportFailure(QStringLiteral("pair %1 Display image preprocessing exception: %2")
                              .arg(pairIndex).arg(QString::fromUtf8(e.what())));
        } catch (...) {
            reportFailure(QStringLiteral("pair %1 Display image preprocessing exception (unknown type)").arg(pairIndex));
        }
    });
}

void ImageDeduplicateWindow::applyDisplayImagesFromCache(int pairIndex, int epoch)
{
    if (epoch != m_dataEpoch) return;

    /*
     * Switching that was previously blocked by "Display image not ready" can now be truly completed.
     * displayPairByIndex will get the m_mutex shared lock, so it must be called outside currentIndexMutex.
     */
    if (m_pendingDisplayIndex >= 0
        && pairIndex == m_pendingDisplayIndex
        && epoch == m_pendingDisplayEpoch) {
        const int target = m_pendingDisplayIndex;
        m_pendingDisplayIndex = -1;
        m_pendingDisplayEpoch = -1;
        displayPairByIndex(target, epoch);
        return;
    }

    std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
    if (pairIndex != m_currentIndex) return;   // The user has already cut it, don't cover the old picture

    QImage imgA, imgB;
    if (!getDisplayCache(pairIndex, imgA, imgB)) return;
    if (imgA.isNull() && imgB.isNull()) return;

    m_pixA = QPixmap::fromImage(imgA);
    m_pixB = QPixmap::fromImage(imgB);

    m_showingA = true;
    m_currentPairImageUnavailable = false;   // The background image was added successfully: the normal corner mark was restored
    m_currentPairImageLoading = false;
    m_displayLoadFailedIndices.remove(pairIndex);   // Even if you have failed before, it is no longer considered a "bad picture"
    m_awaitingPaintSerial = m_display->setPixmap(m_pixA);
    m_display->fitToWidget(true);
    m_display->clearLargeZoomedFlag();

    qDebug() << QStringLiteral("[displayPair] pair=%1 The background loading is completed and the screen is on (A:%2x%3 B:%4x%5)")
                    .arg(pairIndex)
                    .arg(imgA.width()).arg(imgA.height())
                    .arg(imgB.width()).arg(imgB.height());
}

void ImageDeduplicateWindow::showPairImagesUnavailable(int pairIndex, const QString &detail,
                                                      bool stillLoading)
{
    /*
     * The only show ending when pictures are not available.
     *
     * [Why must we clear it instead of keeping the previous pair]
     * The sidebar/corner mark/currentIndex already points to this pair, only the picture is still the previous pair——
     * There is no way for the user to know that what he is looking at is not the current pair. When pressing remove,
     * The files in the "invisible pair" are deleted and cannot be undone.
     * Blank + clear subtitles are the only states that are not deceptive.
     *
     * Clearing is at the "control content" level: setPixmap(QPixmap()) will leave m_pix empty.
     * Next time paint paint background color + corner mark. No waiting here paint ——
     * Waiting for paint to change the status will cause the 3-second bottom-up/failure callbacks to wait for each other.
     */
    m_currentPairImageUnavailable = !stillLoading;
    m_currentPairImageLoading = stillLoading;
    m_pixA = QPixmap();
    m_pixB = QPixmap();
    m_showingA = true;

    if (m_display) {
        m_awaitingPaintSerial = m_display->setPixmap(QPixmap());
        m_display->fitToWidget(true);
        m_display->clearLargeZoomedFlag();
    } else {
        m_awaitingPaintSerial = 0;
    }

    /*
     * The sidebar immediately posts the information + status of this pair.
     * The screen is blank and there is no problem of "old pictures with new numbers";
     * Instead, it must be posted - the user has to rely on the path/size to determine whether the pair should be processed.
     */
    if (m_pendingInfoValid) {
        applyInfoFields(m_pendingInfo);
        m_pendingInfoValid = false;
    }
    m_switchInfoPending = false;

    m_displayPairNumber = pairIndex + 1;
    const QString stateText = stillLoading ? QStringLiteral("Loading")
                                            : QStringLiteral("Picture cannot be displayed");
    setPairLoadingHint(QStringLiteral("%1: pair %2").arg(stateText).arg(m_displayPairNumber));
    if (m_display && m_displayPairTotal > 0) {
        m_display->setStatusBadge(QStringLiteral("%1 · pair %2 / %3 · %4")
                                      .arg(m_showingA ? QStringLiteral("A") : QStringLiteral("B"))
                                      .arg(m_displayPairNumber).arg(m_displayPairTotal)
                                      .arg(stateText),
                                  /*busy=*/true);
    }

    /*
     * Unlock: This pair has been "finalized" (blank + express), the user needs to be able to continue next/previous
     * Or process it by pressing the sidebar information. If it is locked again, it will become "stuck".
     */
    setPairActionButtonsEnabled(true);

    if (!detail.isEmpty())
        logLine(detail, true, 3);
}

QString ImageDeduplicateWindow::displayPairPathsForLog(int pairIndex)
{
    /*
     * Only used for low-frequency logs such as "timeout/failure".
     * If we encounter "a certain pair cannot be opened" in the next round, this line can directly tell us which two pictures it is.
     * No need to guess which two files the pair subscript corresponds to.
     */
    QString pathA, pathB;
    {
        std::shared_lock<std::shared_mutex> lk(m_mutex);
        if (pairIndex < 0 || pairIndex >= (int)m_pairs.size())
            return QStringLiteral("pair %1: subscript out of bounds").arg(pairIndex);
        const auto &p = m_pairs[pairIndex];
        if (!p) return QStringLiteral("pair %1: Null pointer").arg(pairIndex);

        auto pathOf = [this](int idx) -> QString {
            if (idx < 0 || idx >= (int)m_files.size())
                return QStringLiteral("<idx %1 out of range>").arg(idx);
            return m_files[idx].currentPath;
        };
        pathA = pathOf(p->idxA);
        pathB = pathOf(p->idxB);
    }

    // The file existence check is placed outside the lock: on the network disk/slow disk. QFile::exists may be stuck.
    auto decorate = [](const QString &path) -> QString {
        if (path.isEmpty()) return QStringLiteral("<empty path>");
        if (path.startsWith(QLatin1Char('<'))) return path;   // Cross-border occupation
        return path + (QFile::exists(path) ? QString() : QStringLiteral("[File does not exist]"));
    };
    return QStringLiteral("A=%1 | B=%2").arg(decorate(pathA), decorate(pathB));
}

void ImageDeduplicateWindow::onDisplayPairLoadFailed(int pairIndex, int epoch,
                                                     const QString &detail)
{
    /*
     * Background prefetch found that this pair could not be solved.
     *
     * Key: Whether it is "the user is waiting to switch to it" (pending) or "the pair is already on the screen but the image has not arrived yet",
     * The display area must be cleared - otherwise the image of the previous pair will continue to pretend to be this pair.
     * Failures of other pairs in the prefetch window do not disturb the current interface, and only record a line of logs for the first time.
     */
    if (epoch != m_dataEpoch) return;

    const bool firstFailure = !m_displayLoadFailedIndices.contains(pairIndex);
    if (firstFailure)
        m_displayLoadFailedIndices.insert(pairIndex);

    /*
     * Here [not] take currentIndexMutex:
     * displayPairByIndex is going to get m_mutex, and the background sorting thread is
     * "First m_mutex and then currentIndexMutex"; the other way around is lock order reversal (see the top of the document).
     * This function and m_pendingDisplayIndex/m_currentIndex are only read and written in the UI thread.
     * And displayPairByIndex itself will write m_currentIndex under the shared m_mutex.
     */

    // The user is stuck in the state of "waiting for this pair to appear on the screen": the switch is completed directly (displayPair will clear the display area)
    if (m_pendingDisplayIndex == pairIndex && m_pendingDisplayEpoch == epoch) {
        m_pendingDisplayIndex = -1;
        m_pendingDisplayEpoch = -1;
        if (firstFailure) logLine(detail, true, 3);
        displayPairByIndex(pairIndex, epoch);
        return;
    }

    // This pair is currently displayed: clear the remaining previous pair of images (maybe the user hasn’t noticed yet)
    if (m_currentIndex == pairIndex) {
        if (firstFailure) logLine(detail, true, 3);
        if (!m_currentPairImageUnavailable)
            showPairImagesUnavailable(pairIndex, QString());
        return;
    }

    // Neighbors in the prefetch window failed: it does not affect the screen, just record one line for the first time, do not refresh the screen
    if (firstFailure) {
        logDetail(QString("[%1] pair %2 Prefetch failed (current display is not affected): %3")
                    .arg(nowStr()).arg(pairIndex).arg(detail), false, 1);
    }
}

void ImageDeduplicateWindow::displayPair(shared_ptr<PairInfo> PairPtr,int epoch)
{
    /*
     * This function only reads m_pairs/m_files, and a shared lock is added here as needed.
     * The caller (displayPairByIndex) has ensured that m_mutex is in the "shared holding" state,
     * So the lock will not be repeated here; if someone calls it from the exclusive lock context in the future,
     * Depth markers also prevent double locking (see instructions at the top of the document).
     */
    IWD_WITH_MMUTEX_SHARED();

    try{
        int pairIndex = -1;
        {
            if (!PairPtr) return;
            pairIndex = m_currentIndex;   // The caller (displayPairByIndex) has been set
        }

        /*
         * Entering this function = This pair is being placed on the screen. First cancel the "image unavailable" mark left by the previous pair.
         * Successful subsequent cache/background image replenishment will keep false;
         * Explicitly failing the branch will reset it back to true (see showPairImagesUnavailable).
         */
        m_currentPairImageUnavailable = false;
        m_currentPairImageLoading = false;

        /*
         * The side column text is calculated first (it is still in the shared lock at the moment), and then posted when the picture is actually on the screen.
         *
         * Must be placed in setPixmap [Before]: Once a redraw is submitted, it is theoretically possible to
         * It goes to paint between here and the next statement. At that time, a blank will be posted before the text is ready.
         * The calculation itself is pure string assembly (tens of microseconds), and there is no cost in putting it in front.
         */
        m_pendingInfo = makeInfoFields(PairPtr, true);
        m_pendingInfoValid = !m_pendingInfo.isEmpty();
        m_switchInfoPending = true;
        if (!m_pendingInfoValid) {
            /*
             * Cannot be calculated (subscript out of bounds/pair is invalid) - the sidebar will remain empty.
             * The normal process cannot reach this point, so keep a log:
             * Next time "information box blacked out" appears, read this first instead of guessing from the interface.
             */
            logDetail(QString("[%1] The sidebar information of pair %2 cannot be calculated (idxA=%3 idxB=%4 files=%5)")
                        .arg(nowStr()).arg(pairIndex)
                        .arg(PairPtr ? PairPtr->idxA : -1)
                        .arg(PairPtr ? PairPtr->idxB : -1)
                        .arg((int)m_files.size()), true, 3);
        }

        /*
         * Display graph cache strategy: prefetch window (center pair + forward nearest Pending pair + backward nearest non-Invalid pair,
         * Quantity determined by m_prefetchWindow).
         * 1) Hit -> directly on the screen (zero decoding, zero alignment);
         * 2) Miss -> handed over to background prefetching (see the comments of if (!cacheHit) below), the UI thread will never block.
         * The entire cache only covers the pair within the window, and the ones outside will be released immediately when the window slides.
         * Alignment is always native resolution: small upscaled to large size, no downsampling.
         */
        QImage Aimg, Bimg;
        bool cacheHit = false;
        if (pairIndex >= 0)
            cacheHit = getDisplayCache(pairIndex, Aimg, Bimg);

        qDebug() << QStringLiteral("[displayPair] pair=%1 displayPairA/B %2  (A:%3x%4 B:%5x%6)")
                        .arg(pairIndex)
                        .arg(cacheHit ? QStringLiteral("Direct cache hit, no decoding/alignment required")
                                      : QStringLiteral("Missed, transfer to background loading"))
                        .arg(Aimg.width()).arg(Aimg.height())
                        .arg(Bimg.width()).arg(Bimg.height());

        if (!cacheHit) {
            /*
             * [Performance] Never decode + align on UI thread on miss.
             *
             * Completely asynchronous on miss, not synchronized with UI thread ensureMatCached + makeAlignedPair:
             * 32MP It takes more than one second to decode the entire image twice, and holding the global cacheMutex will strangle the background
             * Prefetching and pixel calculation; when decoding fails, an empty image may be written into the display cache. Asynchronous process:
             * - This pair will be included in the window by the following prefetchDisplayWindow (the center pair is ranked first),
             * Decode + align + convert QImage in parallel in the background (see prepareDisplayPairAsync);
             * - After the background is completed, return to UI thread and call applyDisplayImagesFromCache to replace the picture;
             * - During this period, the previous pair of pictures remains on the screen, but the buttons are locked ("Switching" corner mark),
             * No remove/jump can get in (see lock check for applyActionToCurrentPair).
             */
            m_showingA = true;

            auto fileReadable = [this](int fIdx) -> bool {
                if (fIdx < 0 || fIdx >= (int)m_files.size()) return false;
                const FileEntry &fe = m_files[fIdx];
                if (fe.currentPath.isEmpty()) return false;
                if (hasPendingFileOp(fIdx)) return true;   // I'm moving, I can read it after I move.
                return QFile::exists(fe.currentPath);
            };
            const bool aReadable = fileReadable(PairPtr->idxA);
            const bool bReadable = fileReadable(PairPtr->idxB);

            /*
             * In two cases of "definitely not being displayed", the display area must be cleared immediately:
             * 1) The files on both sides do not exist (the background cannot extract anything);
             * 2) This pair has been confirmed to have failed to load (8 seconds timeout/background decoding failure).
             *
             * In both cases, the display area must be cleared, otherwise the previous pair of images will remain on the screen, leaving only the sidebar
             * If replaced with currentIndex, users will delete the wrong files when looking at the old pictures. Show if there is no picture
             * Leave it blank and clearly indicate it with brackets.
             */
            if (!aReadable && !bReadable) {
                showPairImagesUnavailable(pairIndex,
                    QString("[%1] pair %2 The files on both sides do not exist, and the display area has been cleared.")
                        .arg(nowStr()).arg(pairIndex));
            } else if (m_displayLoadFailedIndices.contains(pairIndex)) {
                showPairImagesUnavailable(pairIndex,
                    QString("[%1] The picture of pair %2 cannot be loaded, the display area has been cleared (the previous pair is no longer displayed)")
                        .arg(nowStr()).arg(pairIndex));
            } else {
                logDetail(QString("[%1] pair %2 The display image misses the cache and has been transferred to background loading")
                            .arg(nowStr()).arg(pairIndex));
            }
        } else {
            m_pixA = QPixmap::fromImage(Aimg);
            m_pixB = QPixmap::fromImage(Bimg);

            m_showingA = true;
            m_currentPairImageUnavailable = false;
            m_currentPairImageLoading = false;
            m_displayLoadFailedIndices.remove(pairIndex);   // Can hit cache = last failure has been recovered
            m_awaitingPaintSerial = m_display->setPixmap(m_pixA);
            // Clear right-click zoom in/out mark after displaying new picture group
            m_display->fitToWidget(true);
            m_display->clearLargeZoomedFlag();
        }

        /*
         * The side column information is here [not posted], only calculated at the front:
         * setPixmap only submitted a redraw, and the actual screen will have to wait until the next time paintEvent,
         * Before that, there was still the previous pair of pictures on the screen. Pasting the numbers first was "old picture + new number".
         */
        requestComputePixelForPair(PairPtr,epoch);
    }catch(std::exception&ex){
        logLine(ex.what(), false, 3);
    }

    // request pixel compare
}

void ImageDeduplicateWindow::makeAlignedPair(const cv::Mat &A, const cv::Mat &B, cv::Mat &outA, cv::Mat &outB) const
{
    /*
     * The specific implementation was moved to dedup::makeAlignedPair (deduputils) for the following reasons:
     * - It is pure image processing, not coupled with duplication checking/display, and it is in line with the division of labor in this document when put together;
     * - More importantly: Aspect ratio distortion must be [measured separately] - Now
     * build/import_test/align_test.cpp can be used to run assertions directly.
     * There is no need to guess what the two pictures in the interface will look like.
     */
    dedup::alignPairToCommonSize(A, B, outA, outB);
}

void ImageDeduplicateWindow::computePixelForPair(std::shared_ptr<PairInfo> pairptr,int epoch)
{
    if (!m_enablePixelDiff.load()) {
        return;
    }

    {
        std::lock_guard<std::mutex> lkQueue(m_pixelQueuedMutex);
        std::lock_guard<std::mutex> lkState(pairptr->stateMutex);

        if (pairptr->pixelRatioComputed) return;
        if (m_pixelQueued.find(pairptr) != m_pixelQueued.end()) return;

        m_pixelQueued.insert(pairptr);
    }

    // The denominator of the batch phase has been set once before starting work (see m_pixDiffBulkPhase), and no more +1 can be added here
    if (!m_pixDiffBulkPhase.load(std::memory_order_relaxed)
        && !m_pixDiffProgressFrozen.load(std::memory_order_relaxed))
        m_pixDiffExpectedCount.fetch_add(1);
    computePixelForPairCore(pairptr,epoch);
}
void ImageDeduplicateWindow::requestComputePixelForPair(std::shared_ptr<PairInfo> pairptr,int epoch)
{
    if (!m_enablePixelDiff.load()) {
        return;
    }

    {
        std::lock_guard<std::mutex> lkQueue(m_pixelQueuedMutex);
        std::lock_guard<std::mutex> lkState(pairptr->stateMutex);

        if (pairptr->pixelRatioComputed) return;
        if (m_pixelQueued.find(pairptr) != m_pixelQueued.end()) return;

        m_pixelQueued.insert(pairptr);
    }

    // The denominator of the batch phase has been set once; only single pairs of requests "outside the phase" need to occupy their own space.
    if (!m_pixDiffBulkPhase.load(std::memory_order_relaxed)
        && !m_pixDiffProgressFrozen.load(std::memory_order_relaxed))
        m_pixDiffExpectedCount.fetch_add(1);

    auto task = [this, pairptr,epoch]() {
        computePixelForPairCore(pairptr,epoch);
    };

    if (m_pixelThreadPool) {
        // If you already have FunctionRunnable, you can continue to use it without adding a new class.
        m_pixelThreadPool->start(new FunctionRunnable(task));
    } else {
        task();
    }
}

void ImageDeduplicateWindow::computePixelForPairCore(std::shared_ptr<PairInfo> pairptr,int epoch)
{
    // Make sure to remove the queued flag on any exit paths
    struct AutoUnqueue {
        ImageDeduplicateWindow *wnd;
        std::shared_ptr<PairInfo> ptr;
        AutoUnqueue(ImageDeduplicateWindow *w, std::shared_ptr<PairInfo> i)
            : wnd(w), ptr(std::move(i)) {}
        ~AutoUnqueue() {
            std::lock_guard<std::mutex> lkQueue(wnd->m_pixelQueuedMutex);
            wnd->m_pixelQueued.erase(ptr);
        }
    } au(this, pairptr);

    // To end a pixel diff calculation of pair (including early return failure and abnormal situations), the progress bar must be advanced.
    // Note: It must be defined before try, so that it can also be used in the catch branch——
    // In the past, if the abnormal path did not advance the progress, the progress bar would never be completed.
    auto tickPixelDiffProgress = [this]() {
        /*
         * During the freezing period (final calculation), the progress will not be advanced:
         * The main stage has made done/expected equal (=100%). The supplementary calculation is a repair. The progress bar should not be dragged back.
         */
        if (m_pixDiffProgressFrozen.load(std::memory_order_relaxed)) return;
        const int done = m_pixDiffDoneCount.fetch_add(1) + 1;
        // The denominator uses "the number of tasks actually accepted", not m_pairs.size()
        const int total = std::max(done, m_pixDiffExpectedCount.load());
        requestProgressRefresh(/*scanning=*/false, done, total);
    };

    try {
        cv::Mat aAl, bAl;

        std::shared_lock<std::shared_mutex> lk(m_mutex);

        if(epoch!=m_dataEpoch)
            return;


        auto normalizeToBGR = [this](cv::Mat &m) {
            if (m.empty()) return;
            if (m.type() == CV_8UC3) return;

            try {
                if (m.channels() == 4) {
                    cv::Mat tmp;
                    cv::cvtColor(m, tmp, cv::COLOR_BGRA2BGR);
                    m = tmp;
                } else if (m.channels() == 1) {
                    cv::Mat tmp;
                    cv::cvtColor(m, tmp, cv::COLOR_GRAY2BGR);
                    m = tmp;
                } else {
                    cv::Mat tmp;
                    if (m.depth() != CV_8U) m.convertTo(tmp, CV_8U);
                    else tmp = m;

                    if (tmp.channels() != 3) {
                        std::vector<cv::Mat> chs;
                        cv::split(tmp, chs);
                        if (chs.size() >= 3) {
                            std::vector<cv::Mat> sel{chs[0], chs[1], chs[2]};
                            cv::merge(sel, m);
                        } else {
                            cv::Mat gray;
                            cv::cvtColor(tmp, gray, cv::COLOR_GRAY2BGR);
                            m = gray;
                        }
                    } else {
                        m = tmp;
                    }
                }
            } catch (const std::exception &e) {
                /*
                 * Record the reason for failure (commonly insufficient memory), instead of just leaving the matrix blank and letting the upper layer record it as
                 * pix diff = 1 but there is no way to check.
                 */
                m = cv::Mat();
                logDetail(QString("[%1] Pixel comparison: Conversion to BGR failed: %2")
                            .arg(nowStr()).arg(QString::fromUtf8(e.what())), false, 3);
            } catch (...) {
                m = cv::Mat();
                logDetail(QString("[%1] Pixel comparison: conversion to BGR failed (unknown exception, probably insufficient memory)").arg(nowStr()), false, 3);
            }
        };

        QString pixKey;
        {
            const int idxA = pairptr->idxA;
            const int idxB = pairptr->idxB;

            // Same file identities (path + size + mtime) => same pixel diff.
            // Reusing it makes "scan and pair again with a few new files" cheap
            // and keeps a reopened merge session from recomputing everything.
            if (idxA >= 0 && idxA < (int)m_files.size()
                && idxB >= 0 && idxB < (int)m_files.size()) {
                auto identity = [this](int idx) {
                    const FileEntry &fe = m_files[idx];
                    return QDir::cleanPath(QDir::fromNativeSeparators(fe.currentPath)).toLower()
                           + QLatin1Char('|') + QString::number(fe.filesize)
                           + QLatin1Char('|') + QString::number(fe.modTime);
                };
                pixKey = identity(idxA) + QLatin1Char('\n') + identity(idxB);
                double cachedRatio = 0.0;
                bool cached = false;
                {
                    QMutexLocker locker(&m_pixDiffCacheMutex);
                    const auto hit = m_pixDiffCache.constFind(pixKey);
                    if (hit != m_pixDiffCache.constEnd()) {
                        cached = true;
                        cachedRatio = hit.value();
                    }
                }
                if (cached) {
                    {
                        std::lock_guard<std::mutex> lkState(pairptr->stateMutex);
                        pairptr->pixelRatioComputed = true;
                        pairptr->pixelDiffRatio = cachedRatio;
                    }
                    notifyPixelDiffUpdated(pairptr, epoch);
                    tickPixelDiffProgress();
                    return;
                }
            }

            /*
             * If any cache is hit, it will be reused directly; if it is not hit, it will be loaded and put into LRU calculated by pix.
             * Note: A/B is being used. When LRU is eliminated, avoid them and do not touch the subscripts in the preload cache.
             * (The previous writing method would unconditionally replace releaseMat with the eliminated subscript, which may be displayPair
             * The preload matrix that was thought to be still there is released in advance, causing the cache status to be inconsistent with the actual situation).
             *
             * Here [does not] hold cacheMutex:ensureMatCached to manage the lock by itself, and decoding only occupies the file's
             * matMutex - Otherwise a 1 second decode of 32MP would string all background image tasks into one line.
             *
             * [Must use outMat to get the handle] Don’t read ensure yourself before reading m_files[].m_mat:
             * There is a window between those two steps. Other threads inserting new files into LRU at this time may just eliminate this pair.
             * What is read is an empty matrix - so this pair will fall into the "computation failure" branch below,
             * It is permanently recorded as pixelDiffRatio=1 (the actual measurement of bug: shows that the two identical pictures pix diff=1,
             * After rescanning, it becomes 0).
             */
            cv::Mat A, B;
            const bool okA = ensureMatCached(idxA, 1, idxA, idxB, &A);
            const bool okB = ensureMatCached(idxB, 1, idxA, idxB, &B);
            normalizeToBGR(A);
            normalizeToBGR(B);

            if (A.empty() || B.empty()) {
                /*
                 * The session has ended (closing the window/changing the data set pushed epoch away):
                 * It is **expected** that the matrix cannot be read at this time - clear file will immediately put this pair in
                 * The image determined to be a duplicate is moved to the Recycle Bin, and we come here after it.
                 * Just give up and don't record it as "pixel comparison failed" (that will fill the log with "matrix unavailable").
                 */
                if (epoch != m_dataEpoch.load(std::memory_order_relaxed))
                    return;

                /*
                 * Calculation failed.
                 *
                 * This ratio=1 is an "insignificant" sentinel value, not a real pixel difference.
                 * Record a failure but do not lock it first (leave it for retry). The continuous failure will not fall to 1 until the upper limit is reached.
                 * And write the reason into the log panel. If you directly enter computed=true + ratio=1, the interface will
                 * pix diff=1 will always be displayed, and this pair will never be recalculated again.
                 *
                 * The most common reason for failure is insufficient memory: the instantaneous peak value of a single task is several hundred MB,
                 * Batch scanning multiple concurrently is GB level - allocation exception will be normalizeToBGR
                 * The catch(...) is swallowed silently, and the matrix is empty. See kPixelDiffMemoryBudgetMB.
                 */
                handlePixelDiffFailure(pairptr,
                    QStringLiteral("Matrix is not available idx(%1,%2) A=%3 B=%4 (okA=%5 okB=%6) A path=%7(%8) B path=%9(%10)")
                        .arg(idxA).arg(idxB)
                        .arg(A.empty() ? QStringLiteral("empty") : QStringLiteral("Not empty"))
                        .arg(B.empty() ? QStringLiteral("empty") : QStringLiteral("Not empty"))
                        .arg(okA ? 1 : 0).arg(okB ? 1 : 0)
                        .arg(idxA >= 0 && idxA < (int)m_files.size() ? m_files[idxA].currentPath
                                                                    : QStringLiteral("?"))
                        .arg(idxA >= 0 && idxA < (int)m_files.size()
                                 && QFile::exists(m_files[idxA].currentPath)
                                 ? QStringLiteral("in") : QStringLiteral("Not here"))
                        .arg(idxB >= 0 && idxB < (int)m_files.size() ? m_files[idxB].currentPath
                                                                    : QStringLiteral("?"))
                        .arg(idxB >= 0 && idxB < (int)m_files.size()
                                 && QFile::exists(m_files[idxB].currentPath)
                                 ? QStringLiteral("in") : QStringLiteral("Not here")));
                notifyPixelDiffUpdated(pairptr, epoch);
                tickPixelDiffProgress();
                return;
            }

            makeAlignedPair(A, B, aAl, bAl);

            /*
             * A/B is no longer useful here (only aAl/bAl will be used later).
             * Actively released: they are newly opened 3-channel copies of normalizeToBGR,
             * 32MP is a pair of 186MB - if not released, computePixelDiff
             * When the absdiff/ grayscale is redistributed, the peak values will overlap (this part accounts for 186MB of the measured peak value 714MB).
             */
            A.release();
            B.release();
        }

        if (aAl.type() != CV_8UC3) {
            try {
                cv::Mat tmp;
                aAl.convertTo(tmp, CV_8U);
                if (tmp.channels() != 3) cv::cvtColor(tmp, aAl, cv::COLOR_GRAY2BGR);
                else aAl = tmp;
            } catch (...) {}
        }

        if (bAl.type() != CV_8UC3) {
            try {
                cv::Mat tmp;
                bAl.convertTo(tmp, CV_8U);
                if (tmp.channels() != 3) cv::cvtColor(tmp, bAl, cv::COLOR_GRAY2BGR);
                else bAl = tmp;
            } catch (...) {}
        }

        if (aAl.channels() == 4 && bAl.channels() == 3) cv::cvtColor(aAl, aAl, cv::COLOR_BGRA2BGR);
        else if (bAl.channels() == 4 && aAl.channels() == 3) cv::cvtColor(bAl, bAl, cv::COLOR_BGRA2BGR);

        if (aAl.size() != bAl.size()) {
            cv::resize(bAl, bAl, aAl.size(), 0, 0, cv::INTER_LINEAR);
        }

        if (aAl.empty() || bAl.empty() || aAl.size() != bAl.size() || aAl.channels() != bAl.channels()) {
            if (epoch != m_dataEpoch.load(std::memory_order_relaxed))
                return;   // Same as above: the session has ended, not really a failure
            const int fA = pairptr->idxA, fB = pairptr->idxB;
            handlePixelDiffFailure(pairptr,
                QStringLiteral("Size/type mismatch A(%1x%2 ch=%3 t=%4) B(%5x%6 ch=%7 t=%8) A=%9 B=%10")
                    .arg(aAl.cols).arg(aAl.rows).arg(aAl.channels()).arg(aAl.type())
                    .arg(bAl.cols).arg(bAl.rows).arg(bAl.channels()).arg(bAl.type())
                    .arg(fA >= 0 && fA < (int)m_files.size() ? m_files[fA].currentPath : QStringLiteral("?"))
                    .arg(fB >= 0 && fB < (int)m_files.size() ? m_files[fB].currentPath : QStringLiteral("?")));

            notifyPixelDiffUpdated(pairptr, epoch);

            tickPixelDiffProgress();
            return;
        }


        cv::Mat grayDiff;
        double pixDiffRatio = 1.0;
        double meanDiff = 1.0;

        try {
            std::tie(grayDiff, pixDiffRatio, meanDiff) = dedup::computePixelDiff(aAl, bAl, 0.0);
        } catch (...) {
            cv::Mat diff;
            cv::absdiff(aAl, bAl, diff);
            cv::cvtColor(diff, grayDiff, cv::COLOR_BGR2GRAY);
            cv::Mat th;
            cv::threshold(grayDiff, th, 16.0, 255, cv::THRESH_BINARY);
            pixDiffRatio = (double)cv::countNonZero(th) / (th.rows * th.cols);
            meanDiff = (double)cv::mean(grayDiff)[0] / 255.0;
        }

        /*
         * Diagnosis: The difference is almost 100% but the dimensions on both sides are [identical].
         *
         * Only the really suspicious ones are discussed: hash says "these two are almost the same" (pHash/dHash are both very close),
         * The pixels are reported to be 99.9% different - that may be an alignment/photography error.
         *
         * Only suspicious pairs with similar hashes (pHash/dHash are both very close) but pixel differences close to 100%
         * "Abnormal result"; only output qDebug for pairs with different general content to avoid flooding the screen with real problems.
         */
        if (pixDiffRatio > 0.999 && aAl.size() == bAl.size()) {
            int pHashD = INT_MAX, dHashD = INT_MAX;
            {
                std::lock_guard<std::mutex> lkState(pairptr->stateMutex);
                pHashD = pairptr->pHashDistance;
                dHashD = pairptr->dHashDistance;
            }
            const bool hashSaysSame = (pHashD <= 2 && dHashD <= 2);

            const int fA = pairptr->idxA, fB = pairptr->idxB;
            const QString pathA = (fA >= 0 && fA < (int)m_files.size())
                                      ? m_files[fA].currentPath : QStringLiteral("?");
            const QString pathB = (fB >= 0 && fB < (int)m_files.size())
                                      ? m_files[fB].currentPath : QStringLiteral("?");
            if (hashSaysSame) {
                logLine(QString("[%1] The pixel comparison result is abnormal: the hash is consistent (pHash=%2 dHash=%3) but the pixel diff=%4,"
                                "Same size %5x%6 A=%7 B=%8")
                            .arg(nowStr()).arg(pHashD).arg(dHashD)
                            .arg(pixDiffRatio, 0, 'f', 9)
                            .arg(aAl.cols).arg(aAl.rows)
                            .arg(pathA).arg(pathB), false, 3);
            } else {
                qDebug() << QStringLiteral("[pixelDiff] The same size but the difference is close to 100% (the hash is also different, which is normal):"
                                           " pair pHash=%1 dHash=%2 diff=%3")
                                .arg(pHashD).arg(dHashD).arg(pixDiffRatio, 0, 'f', 6);
            }
        }

        /*
         * Note: Never cache the display image transferred by aAl/bAl here!
         * This function will run once for all pair, and each pair of cached two full-resolution images is the GB-level memory.
         * The display image is temporarily constructed by displayPair when it needs to be displayed (only the current pair).
         * aAl/bAl/grayDiff are all local variables and are released when the function returns.
         */
        {
            std::lock_guard<std::mutex> lk_pair(pairptr->stateMutex);
            pairptr->pixelRatioComputed = true;
            pairptr->pixelDiffRatio = pixDiffRatio;
        }
        if (!pixKey.isEmpty()) {
            QMutexLocker locker(&m_pixDiffCacheMutex);
            m_pixDiffCache.insert(pixKey, pixDiffRatio);
        }

        // The second level progress bar: after calculating the pair pixel diff, advance once
        tickPixelDiffProgress();

        // Send the result back to the row of UI: refresh list + (if it is the currently displayed pair) information panel
        notifyPixelDiffUpdated(pairptr, epoch);
    }
    catch (const cv::Exception &e) {
        handlePixelDiffFailure(pairptr,
            QStringLiteral("cv::Exception: %1").arg(QString::fromUtf8(e.what())));
        notifyPixelDiffUpdated(pairptr, epoch);
        tickPixelDiffProgress();
    }
    catch (const std::exception &e) {
        handlePixelDiffFailure(pairptr,
            QStringLiteral("std::exception: %1").arg(QString::fromUtf8(e.what())));
        notifyPixelDiffUpdated(pairptr, epoch);
        tickPixelDiffProgress();
    }
    catch (...) {
        handlePixelDiffFailure(pairptr, QStringLiteral("Unknown exception"));
        notifyPixelDiffUpdated(pairptr, epoch);
        tickPixelDiffProgress();
    }
}

bool ImageDeduplicateWindow::handlePixelDiffFailure(std::shared_ptr<PairInfo> pairptr,
                                                   const QString &reason)
{
    if (!pairptr) return false;

    int fails = 0;
    bool latched = false;
    {
        std::lock_guard<std::mutex> lkState(pairptr->stateMutex);
        fails = ++pairptr->pixelDiffFailures;
        latched = (fails >= kPixelDiffMaxFailures);
        if (latched) {
            // Continuous failures reach the upper limit: Complete 1 (=100% difference) as a sentry, stop retrying
            pairptr->pixelRatioComputed = true;
            pairptr->pixelDiffRatio = 1.0;
        } else {
            // Don’t lock it up first, and leave it to retry later (switch to this pair next time/single-threaded compensation)
            pairptr->pixelRatioComputed = false;
        }
    }

    /*
     * The level goes according to the result:
     * · The retry limit has not yet been reached -> Detail(1): This is an intermediate state of "retry later", not a fault;
     * · The upper limit has been reached -> Warning(3): This pair will never be calculated, the user should know.
     * In the past, it was always Info, and it was mixed with "real faults" and the severity was not clear.
     */
    logDetail(QString("[%1] Pixel comparison failed (%2 time): %3 —— %4")
                .arg(nowStr()).arg(fails).arg(reason)
                .arg(latched ? QStringLiteral("Retry limit reached, marked as calculated (=1)")
                             : QStringLiteral("Will try again later")),
            false, latched ? 3 : 1);
    return latched;
}

void ImageDeduplicateWindow::notifyPixelDiffUpdated(std::shared_ptr<PairInfo> pairptr, int epoch)
{
    if (!pairptr) return;

    /*
     * pixel diff After having the result (calculated/or determined not to be calculated), send the result back to UI.
     * Delivered to the UI thread through the queue, so it can be called from any background thread.
     *
     * Do two things:
     * 1) Refresh that row in the list - in the past, the list was not touched at all, and the list would always stop at
     * "pix diff: computing...", have to wait for the next time rebuildPairList (cut picture/status change)
     * Just added it, it looks like "the results were not written back";
     * 2) If the pair is showing, refresh the information panel.
     */
    QMetaObject::invokeMethod(this, [this, pairptr, epoch]() {
        std::shared_lock<std::shared_mutex> lk(m_mutex);
        if (epoch != m_dataEpoch) return;
        /*
         * Register "This thread already holds m_mutex": There is another one below refreshPairListRow
         * IWD_WITH_MMUTEX_SHARED, if it is not registered, it will take it again while already holding the shared lock.
         */
        MMutexScope mScope(g_iwdMMutexDepth);

        const int pairIdx = static_cast<int>(
            std::find(m_pairs.begin(), m_pairs.end(), pairptr) - m_pairs.begin());
        if (pairIdx < 0 || pairIdx >= (int)m_pairs.size()) return;   // No longer in the list

        refreshPairListRow(pairIdx);

        std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
        if (m_currentIndex >= 0 && m_currentIndex < (int)m_pairs.size()
            && m_pairs[m_currentIndex] == pairptr) {
            /*
             * Read only FileEntry field, do not touch stateMutex of pair - already held here
             * If you stack currentIndexMutex and the caller's lock, it will easily lock itself.
             */
            updateInfoPanelForPair(pairptr, m_showingA);
        }
    }, Qt::QueuedConnection);
}

void ImageDeduplicateWindow::onDisplayImagePainted(quint64 serial)
{
    /*
     * Always refresh the title/background color first (it reflects who is on the left A/B, regardless of "change the image or not").
     */
    updateWindowTitleAndBackground(m_showingA);

    /*
     * Only when "the one I replaced" is actually drawn can the switch be considered completed.
     *
     * You cannot use "paint, even if it comes" - corner mark redrawing and partial refresh will all end here.
     * That will unlock the button and clear "Switching" before the new picture arrives.
     * The user happens to press remove in this gap facing the last pair of pictures that are stuck.
     * If the serial number does not match, it will return directly: the old picture is still drawn on the screen, and the protection will continue to be effective.
     */
    if (m_awaitingPaintSerial == 0 || serial != m_awaitingPaintSerial)
        return;
    m_awaitingPaintSerial = 0;

    /*
     * Paste the sidebar: The text is displayPair. It is good to hold the lock in it. Here it is only setText.
     * Never touch m_pairs/m_files, nor take m_mutex (the background pix diff/ sort will hold an exclusive lock for a long time).
     */
    if (m_pendingInfoValid) {
        applyInfoFields(m_pendingInfo);
        m_pendingInfoValid = false;
    }
    m_switchInfoPending = false;

    /*
     * The status prompt ends: the "Switching" line in the sidebar is cleared, and the corner mark is replaced by the permanent pair number.
     * The persistence is intentional - when two adjacent pairs of pictures look the same, this is the only signal that can determine "cut or not".
     *
     * But the line "Picture cannot be displayed" cannot be cleared: it describes the current status of the pair.
     * Not a temporary prompt of "switching in progress".
     */
    if (!m_currentPairImageUnavailable && !m_currentPairImageLoading)
        setPairLoadingHint(QString());
    if (m_display && m_displayPairTotal > 0) {
        /*
         * Whether the picture with A/B: in the corner mark is A or B could only be guessed by the title bar or sidebar in the past;
         * And when two pairs of adjacent pictures are exactly the same, the remaining number in the title bar will not necessarily change.
         * Let the corner mark speak for itself clearly, and with the real-time updates in toggleAB(), it can be easily recognized at a glance.
         *
         * When the picture cannot be displayed (blank), it must be written out additionally: otherwise paint of a blank picture will change the corner mark
         * Painted as ordinary "A · pair N / M", it looks like "the picture is black" instead of "this pair has no picture".
         */
        QString badge = QStringLiteral("%1 · pair %2 / %3")
                            .arg(m_showingA ? QStringLiteral("A") : QStringLiteral("B"))
                            .arg(m_displayPairNumber).arg(m_displayPairTotal);
        if (m_currentPairImageUnavailable)
            badge += QStringLiteral("· Picture cannot be displayed");
        else if (m_currentPairImageLoading)
            badge += QStringLiteral("· Loading");
        m_display->setStatusBadge(badge,
                                  /*busy=*/m_currentPairImageUnavailable || m_currentPairImageLoading);
    }

    setPairActionButtonsEnabled(true);
}

void ImageDeduplicateWindow::updateWindowTitleAndBackground(bool showingAisLeft)
{
    /*
     * In filter mode, the titles belong to the updateFilterUi() tube (FILTER...):
     * Otherwise, every time a picture is drawn, it will be overwritten by "A <remaining total>" here.
     * Users will not be able to see that they are being filtered.
     */
    if (m_filter.active) {
        updateFilterUi();
    } else {
        int remaining = (int)m_pairs.size() - (m_currentIndex + 1);
        QString which = showingAisLeft ? "A" : "B";
        setWindowTitle(QString("%1 %2").arg(which).arg(remaining));
    }

    /*
     * A/B side prompt color QSS attribute filter (see .ui
     * QWidget#ImageDeduplicateWindow[abSide="..."]). Do not call directly on the control
     * setStyleSheet("background-color:..."):setStyleSheet will replace the entire style sheet.
     * Wash out all QSS (including QPushButton color) on .ui.
     *
     * After the dynamic attribute changes, QSS will not automatically recalculate the match. It must be unpolish/polish; the display control is
     * Self-drawn (paintEvent takes palette().window() and fill in the bottom), only reads the data hanging on itself
     * rules, so also repolish. This function will be called every time the picture is drawn. When the properties have not changed, it will be called directly.
     * Return to avoid repeated recalculation.
     */
    const QString side = showingAisLeft ? QStringLiteral("A") : QStringLiteral("B");
    /*
     * The attributes are hung on the content panel: after changing to LiteWindow, QWidget#ImageDeduplicateWindow in .ui
     * The rule selects the content panel (its objectName was changed to this name in ctor),
     * If the attributes are attached to the window itself, they will not match.
     */
    QWidget *panel = contentWidget();
    if (!panel) panel = this;
    if (panel->property("abSide").toString() == side) return;

    panel->setProperty("abSide", side);
    panel->style()->unpolish(panel);
    panel->style()->polish(panel);
    panel->update();
}

/*
 * Count the "sidebar text for this pair" (without issuing the UI call).
 * Must be called in a context holding m_mutex - it reads m_files.
 * The field order is fixed and corresponds one-to-one to the label array in applyInfoFields.
 */
QVector<ImageDeduplicateWindow::InfoField>
ImageDeduplicateWindow::makeInfoFields(const std::shared_ptr<PairInfo> &p, bool showingAisLeft) const
{
    QVector<InfoField> f;
    if (!p) return f;
    if (p->idxA < 0 || p->idxA >= (int)m_files.size()) return f;
    if (p->idxB < 0 || p->idxB >= (int)m_files.size()) return f;

    const FileEntry &fa = m_files[p->idxA];
    const FileEntry &fb = m_files[p->idxB];

    const FileEntry *left = showingAisLeft ? &fa : &fb;
    const FileEntry *right = showingAisLeft ? &fb : &fa;

    auto add = [&f](const QString &text, const QString &color = QString()) {
        f.push_back({text, color});
    };

    /* 0/1: Path (without color rule, follow QSS) */
    add(fa.currentPath);
    add(fb.currentPath);

    /* 2: Size comparison */
    const long leftArea = (long)left->size.width() * left->size.height();
    const long rightArea = (long)right->size.width() * right->size.height();
    const QString sizeLeft = QString("%1x%2").arg(left->size.width()).arg(left->size.height());
    const QString sizeRight = QString("%1x%2").arg(right->size.width()).arg(right->size.height());
    const double sizeLeftDouble = left->size.width() * left->size.height();
    const double sizeRightDouble = right->size.width() * right->size.height();
    const QString cmp = (leftArea == rightArea) ? QStringLiteral("=")
                                                : ((leftArea > rightArea) ? QStringLiteral(">")
                                                                          : QStringLiteral("<"));
    const QString sizeColor = (cmp == QStringLiteral("=")) ? QStringLiteral("white")
                                                           : ((cmp == QStringLiteral(">")) ? QStringLiteral("green")
                                                                                           : QStringLiteral("red"));
    add(QString("Size: %1 %2 %3 (%4%)").arg(sizeLeft).arg(cmp).arg(sizeRight)
            .arg(sizeRightDouble != 0.0 ? sizeLeftDouble / sizeRightDouble * 100 : 0.0),
        sizeColor);

    /* 3: Format/Quality */
    const int frLeft  = qualityRank(*left);
    const int frRight = qualityRank(*right);
    const QString fmtColor = (frLeft > frRight) ? QStringLiteral("green")
                                                : ((frLeft < frRight) ? QStringLiteral("red")
                                                                      : QStringLiteral("white"));
    /* In brackets is the estimated value of qualityRank:JPEG using DQT. The lossless format is fixed at 101, and it is -1 when it cannot be estimated. */
    add(QString("Format: %1(%2) vs %3(%4)").arg(left->format).arg(frLeft)
            .arg(right->format).arg(frRight),
        fmtColor);

    /* 4: File size */
    add(QString("File size: %1 KB vs %2 KB (%3%)").arg(left->filesize / 1024)
            .arg(right->filesize / 1024)
            .arg(right->filesize != 0 ? 100.0 * (double)left->filesize / (double)right->filesize : 0.0),
        (left->filesize == right->filesize) ? QStringLiteral("white")
                                            : (left->filesize > right->filesize ? QStringLiteral("green")
                                                                                : QStringLiteral("red")));

    /* 5/6: Hash distance */
    add(QString("pHash distance: %1").arg(p->pHashDistance), QStringLiteral("white"));
    add(QString("d: %1").arg(p->dHashDistance), QStringLiteral("white"));

    /* 7: Pixel difference */
    if (p->pixelRatioComputed) {
        add(QString("Pixel diff ratio: %1").arg(p->pixelDiffRatio, 0, 'f', 8),
            (p->pixelDiffRatio <= m_pixdiffThreshold) ? QStringLiteral("green")
                                                      : QStringLiteral("yellow"));
    } else {
        add(QStringLiteral("Pixel diff: computing..."), QStringLiteral("white"));
    }

    return f;
}

void ImageDeduplicateWindow::applyInfoFields(const QVector<InfoField> &fields)
{
    QLabel *labels[] = {ui.lb_path_a, ui.lb_path_b, ui.lb_pixel, ui.lb_fmt,
                        ui.lb_size, ui.lb_phash, ui.lb_dhash, ui.lb_pix_diff};
    const int n = int(sizeof(labels) / sizeof(labels[0]));

    for (int i = 0; i < n && i < fields.size(); ++i) {
        QLabel *l = labels[i];
        if (!l) continue;
        const InfoField &f = fields[i];
        if (!f.color.isEmpty())
            l->setStyleSheet(QString("color:%1").arg(f.color));
        l->setText(f.text);
    }
    if (ui.info_widget) ui.info_widget->update();
}

void ImageDeduplicateWindow::updateInfoPanelForPair(std::shared_ptr<PairInfo> p, bool showingAisLeft)
{
    /*
     * The subscripts of this pair may be old (the sorting just replaced m_pairs/data generation),
     * There is an out-of-bounds check in makeInfoFields: I would rather not fill in the entire block than collapse.
     */
    const QVector<InfoField> fields = makeInfoFields(p, showingAisLeft);
    if (fields.isEmpty()) return;
    applyInfoFields(fields);
}

void ImageDeduplicateWindow::clearSideInfoForLoading()
{
    /*
     * Only clear the field "Describe this pair of pictures" and leave static titles like label / label_2 untouched.
     * On the screen at this moment is still the same pair of pictures: if the sidebar continues to write numbers, the user has no clue at all
     * Determine that "the picture you are seeing now" and "the numbers in the sidebar" are not the same pair.
     */
    QLabel *labels[] = {ui.lb_path_a, ui.lb_path_b, ui.lb_phash, ui.lb_dhash,
                        ui.lb_pixel, ui.lb_fmt, ui.lb_size, ui.lb_pix_diff,
                        ui.lb_diff_rate};
    for (QLabel *l : labels) {
        if (l) l->clear();
    }
    /*
     * At the same time, the batch of text that was "calculated but not posted yet" will be invalidated.
     * If it is not clear, the next time paint (maybe just a window redraw) will replace the previous pair/the pair of numbers that have not yet been displayed.
     * Pasted into the newly cleared box - it becomes "Screen and sidebar are not the same pair" again.
     */
    m_pendingInfoValid = false;
    m_pendingInfo.clear();
    if (ui.info_widget) ui.info_widget->update();
}

void ImageDeduplicateWindow::setPairLoadingHint(const QString &text)
{
    if (!ui.lb_diff_rate) return;

    if (text.isEmpty()) {
        ui.lb_diff_rate->setStyleSheet(QStringLiteral("color: rgb(255, 255, 255);"));
        ui.lb_diff_rate->clear();
    } else {
        /* Highlight (amber): You can tell at a glance "This is not data, this is status" */
        ui.lb_diff_rate->setStyleSheet(QStringLiteral("color: rgb(255, 200, 90); font-weight: 600;"));
        ui.lb_diff_rate->setText(text);
    }
    if (ui.info_widget) ui.info_widget->update();
}

void ImageDeduplicateWindow::beginPairSwitchHint(int pairIndex)
{
    m_displayPairNumber = pairIndex + 1;
    m_displayPairTotal  = (int)m_pairs.size();

    const QString pos = QStringLiteral("pair %1 / %2").arg(m_displayPairNumber).arg(m_displayPairTotal);
    setPairLoadingHint(QStringLiteral("Switching:") + pos);
    if (m_display)
        m_display->setStatusBadge(QStringLiteral("%1 · Switching · %2")
                                      .arg(m_showingA ? QStringLiteral("A")
                                                      : QStringLiteral("B"), pos),
                                  /*busy=*/true);
}

void ImageDeduplicateWindow::setPairActionButtonsEnabled(bool on)
{
    QPushButton *btns[] = {ui.btn_rm_a, ui.btn_rm_b, ui.btn_rm_both, ui.btn_jmp,
                           ui.btn_previous, ui.btn_next, ui.btn_auto_rm};

    if (!on) {
        if (m_pairActionButtonsLocked) return;   // Already locked: Don’t regard the “post-lock state” as the baseline
        m_pairActionButtonsLocked = true;
        m_pairActionButtonsPrev.clear();
        for (QPushButton *b : btns) {
            if (!b) continue;
            m_pairActionButtonsPrev.push_back({QPointer<QPushButton>(b), b->isEnabled()});
            b->setEnabled(false);
        }
        return;
    }

    if (!m_pairActionButtonsLocked) return;
    m_pairActionButtonsLocked = false;
    for (const auto &e : m_pairActionButtonsPrev) {
        if (e.first) e.first->setEnabled(e.second);   // Restore the state before locking (the filtered state may be gray originally)
    }
    m_pairActionButtonsPrev.clear();
}

void ImageDeduplicateWindow::toggleAB()
{
    if (!m_display) return;

    /*
     * A/B switching is prohibited during "switching" (the new picture has not yet appeared on the screen):
     * At this time, the previous pair of pictures is still on the screen, and switching is meaningless; more importantly, setPixmap will increase automatically.
     * The picture change serial number of the control, and m_awaitingPaintSerial deliberately does not change accordingly (see the note below) ——
     * paint cannot be matched any time after that. The protection must wait for 3 seconds and force the end.
     * Or it stays stuck until it times out in 8 seconds. When the user presses the button again after the screen is on, the effect is exactly the same.
     */
    if (m_pairActionButtonsLocked) return;

    auto vp = m_display->getViewport();
    m_showingA = !m_showingA;
    if (m_showingA) m_display->setPixmap(m_pixA);
    else m_display->setPixmap(m_pixB);
    m_display->setViewport(vp);

    /*
     * The corner mark in the lower left corner is simultaneously replaced with the new A/B.
     * This is "swapping the left and right inside the same pair", without passing through the ending path of onDisplayImagePainted.
     * If you don't change it here, the corner mark will always stay on the side before the switch.
     * busy Keep the current state: Don't downgrade it to a permanent color while waiting for the screen to appear.
     */
    if (m_displayPairTotal > 0) {
        QString badge = QStringLiteral("%1 · pair %2 / %3")
                            .arg(m_showingA ? QStringLiteral("A") : QStringLiteral("B"))
                            .arg(m_displayPairNumber).arg(m_displayPairTotal);
        if (m_currentPairImageUnavailable)
            badge += QStringLiteral("· Picture cannot be displayed");
        else if (m_currentPairImageLoading)
            badge += QStringLiteral("· Loading");
        m_display->setStatusBadge(badge,
                                  /*busy=*/m_currentPairImageUnavailable
                                      || m_currentPairImageLoading
                                      || m_awaitingPaintSerial != 0);
    }
    /*
     * Deliberately [not] updated m_awaitingPaintSerial: This is the same pair with internal replacement of left and right.
     * If it counts as "the new picture has been uploaded to the screen", the protection of the cut picture that has not yet been completed will be released in advance.
     */
    if (m_currentIndex >= 0 && m_currentIndex < m_pairs.size()) {
        /* Similarly, stateMutex cannot be held externally. The reason is shown above. */
        updateInfoPanelForPair(m_pairs[m_currentIndex], m_showingA);
        /*
         * The sidebar text is calculated by "pressing which side is on the left". A/B Replacement, previously prepared for "waiting for the screen to appear"
         * That batch of text has expired - if it is not recalculated, the next paint will be posted using the old left-right relationship.
         */
        if (m_switchInfoPending) {
            m_pendingInfo = makeInfoFields(m_pairs[m_currentIndex], m_showingA);
            m_pendingInfoValid = !m_pendingInfo.isEmpty();
        }
    }
}

void ImageDeduplicateWindow::onDisplayLeftClicked()
{
    // If Ctrl is pressed, perform quick deletion (consistent with button behavior), otherwise perform default switching (toggle)
    if (QApplication::keyboardModifiers() & Qt::ControlModifier) {
        /*
         * This is an entrance to "directly change status/move files", so it must go through the same set of gates as the button:
         * · The display picture is not on the screen yet (buttons are locked) -> the previous pair is still on the screen, and if you delete it, it will be wrong;
         * · The directory direction is undetermined (FolderCompare is on) -> A/B, whichever is on the left is undetermined, and the file cannot be moved;
         * · The semantics are different in the filtering state (only delete the other side), leave it to filterApplyAction.
         */
        if (m_pairActionButtonsLocked) {
            createFloatingLabel(this, QStringLiteral("The picture is not on the screen yet, please wait until the pair is displayed before proceeding."));
            return;
        }
        if (blockedByFolderDecision(QStringLiteral("Ctrl+ click")))
            return;
        if (m_filter.active) {
            /*
             * Ctrl+left-click = keep the picture currently on screen (same rule as
             * the normal mode below).
             *   · Showing A: A is the anchor (removed when entering the filter),
             *     keeping it deletes the other side B -> RemoveB.
             *   · Showing B: B is the only live side left in this row; keeping B
             *     must NOT delete B. The "other side" is the anchor which is
             *     already gone, so this row is resolved as kept -> Skip (which
             *     also undoes any own removal of B if it had been deleted before).
             */
            if (m_showingA)
                filterApplyAction(ActionRecord::RemoveB);
            else
                filterApplyAction(ActionRecord::Skip);
            return;
        }

        std::shared_lock<std::shared_mutex> lk(m_mutex);
        std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
        if (m_currentIndex < 0 || m_currentIndex >= (int)m_pairs.size()) return;
        shared_ptr<PairInfo> pairPtr = m_pairs[m_currentIndex];

        // Same as the button/shortcut key: do not move the same file again while the last operation is still waiting for disk download.
        if (m_awaitFileOpPair) {
            if (m_pairFileOpsInFlight.value(m_awaitFileOpPair.get(), 0) <= 0)
                m_awaitFileOpPair.reset();
            else if (pairPtr == m_awaitFileOpPair) {
                createFloatingLabel(this, QStringLiteral("This pair is still waiting for the results of the disk operation. Please wait a moment."));
                logDetail(QString("[%1] Ignore Ctrl+ click: The last operation is still waiting for placement.").arg(nowStr()));
                return;
            }
        }
        // If A (left) is currently displayed, then Ctrl+ click -> delete B; otherwise delete A
        ActionRecord::Type type = m_showingA ? ActionRecord::RemoveB : ActionRecord::RemoveA;

        {
            std::lock_guard<std::mutex> lkState(pairPtr->stateMutex);
            if (pairLooksInvalid(pairPtr->state, pairPtr->invalidMask)) {
                createFloatingLabel(this, QStringLiteral("This pair is invalid; use its right-click menu (Restore / Jump / Remove)"));
                return;
            }
            applyActionToPair(pairPtr, type);
        }
        /*
         * The left button of Ctrl+ is also "one pair processing at a time", which is the same as the button/shortcut key of pop.
         * I missed it here before - there is sound when pressing a/s/d, but the sound is muted when clicking the same thing on Ctrl+. It seems that it does not take effect.
         * (The filter branch is passed to filterApplyAction above, and it will broadcast by itself.)
         */
        dedupenv::playSound(DedupSound::SingleAction);
        // Immediately refresh the operated row, and then rebuild the table (the row of Invalid will also be changed accordingly);
        // ScrollNever: scrolls to the following displayPairByIndex (nextIndex)
        refreshPairListRow(m_currentIndex);
        finalizePairStateChange(DuplicatePairListView::ScrollNever);

        logDetail(QString("[%1] Ctrl+click performed remove (%2)").arg(nowStr()).arg((type==ActionRecord::RemoveA) ? "RemoveA" : "RemoveB"));

        /*
         * The same set of buttons as a/s/d/: this step is really joining the team. Don’t move forward yet. rename.
         * Success -> advance in handleFileOpResult; failure -> status rollback, stay in this pair and prompt to retry/skip.
         */
        if (holdAdvanceUntilFileOpsSettle(pairPtr)) {
            logDetail(QString("[%1] Ctrl+click: pair %2 The disk operation has been submitted, wait until the disk is placed before moving forward")
                        .arg(nowStr()).arg(m_currentIndex));
            return;
        }

        int nextIndex = findNextPending();

        if (nextIndex >= 0 && nextIndex<m_pairs.size()) {
            displayPairByIndex(nextIndex,m_dataEpoch);
        } else {
            // No more pending pairs
            showNoMorePairs();
        }

    } else {
        std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
        // Non-Ctrl left button: switch display
        toggleAB();
    }
}


void ImageDeduplicateWindow::onDisplayRightClicked()
{
    toggleAB();
}

void ImageDeduplicateWindow::applyActionToPair(shared_ptr<PairInfo> pairptr, ActionRecord::Type type,
                                               QVector<int>* changedRows)
{
    if (!pairptr) return;

    const int idxA = pairptr->idxA;
    const int idxB = pairptr->idxB;

    /*
     * Out-of-bounds check: This function will be called thousands of times in the batch cycle. Once a idx of pair
     * The data generation (stale epoch) falls outside m_files, and the following m_files[idxA] is constructed in Debug
     * Here is "vector subscript out of range" -> abort().
     * The normal process will not occur, but the cost of crash is much higher than two more comparisons here.
     */
    if (idxA < 0 || idxA >= (int)m_files.size()
        || idxB < 0 || idxB >= (int)m_files.size()) {
        logDetail(QString("[%1] applyActionToPair Skip: File subscript out of bounds idxA=%2 idxB=%3 files=%4")
                    .arg(nowStr()).arg(idxA).arg(idxB).arg(m_files.size()), true, 3);
        return;
    }

    FileEntry &A = m_files[idxA];
    FileEntry &B = m_files[idxB];
    const PairState prevState = pairptr->state;

    /*
     * Put the timestamp of "how many actions".
     * The import sorting will generate a file operation plan uniformly after the window is closed. One file may be used by two pair at the same time.
     * If it is judged as a conflicting operation (see the description of PairInfo::decisionSeq), then this serial number will be used.
     * The decision is based on the user’s final intention. It is not used in the normal deduplication mode, and there are no side effects if you write it (atomic).
     */
    if (type != ActionRecord::None)
        pairptr->decisionSeq = ++m_decisionSeq;

    /*
     * Restore a file (move it back to duplicate).
     * optimisticState Pass -1: The pair status here is not determined by recovery——
     * The caller's switch writes the final state later, and should not roll back to an intermediate state if recovery fails;
     * Failed file-level rollback + Invalid flag fix is responsible for handleFileOpResult.
     */
    auto restoreIfNeeded = [&](int fileIdx, FileEntry& file) {
        if (!file.inDuplicate) return;
        if (restoreFromDuplicate(fileIdx, pairptr))
            markRelatedPairsValidState(file, pairptr, true, changedRows);
    };

    /*
     * Remove a file.
     *
     * Two types of situations "it seems that it has not been moved but has actually been moved" are handled internally by moveToDuplicate:
     * 1) The file is already in duplicate (FileEntry::inDuplicate is true - including "queued"
     * Want to move in" but have not moved physically yet, because FileEntry is optimistically updated);
     * 2) There is no file in the location pointed to by currentPath - it has been moved elsewhere, or the user deleted it manually.
     * Both of these must let the status fall successfully, otherwise "click Remove B" will appear, but the pair is still Pending,
     * And the image has been removed" freeze state.
     *
     * Physics rename is now executed serially in the background. The optimistic state/rollback state passed here is only used for
     * Restore the pair state when "the move really failed".
     */
    auto removeFile = [&](int fileIdx, int optimisticState) -> bool {
        return moveToDuplicate(fileIdx, pairptr, optimisticState, (int)prevState);
    };

    switch (type) {
    case ActionRecord::RemoveA: {
        // If B was removed before, restore B first
        if (prevState == PairState::RemovedB ||
            prevState == PairState::RemovedBoth)
        {
            restoreIfNeeded(idxB, B);
        }

        // Remove A
        if (removeFile(idxA, (int)PairState::RemovedA)) {
            pairptr->state = PairState::RemovedA;
            markRelatedPairsValidState(A, pairptr, false, changedRows);
        }
        break;
    }

    case ActionRecord::RemoveB: {
        // If A was removed before, restore A first
        if (prevState == PairState::RemovedA ||
            prevState == PairState::RemovedBoth)
        {
            restoreIfNeeded(idxA, A);
        }

        // Remove B
        if (removeFile(idxB, (int)PairState::RemovedB)) {
            pairptr->state = PairState::RemovedB;
            // Check whether A is also referenced in other pair, if so, mark it as InvalidA
            markRelatedPairsValidState(B, pairptr, false, changedRows);
        }
        break;
    }

    case ActionRecord::RemoveBoth: {
        // Remove A
        removeFile(idxA, (int)PairState::RemovedBoth);
        markRelatedPairsValidState(A, pairptr, false, changedRows);

        // Remove B
        removeFile(idxB, (int)PairState::RemovedBoth);
        markRelatedPairsValidState(B, pairptr, false, changedRows);

        pairptr->state = PairState::RemovedBoth;
        break;
    }

    case ActionRecord::Skip: {
        pairptr->state = PairState::Skipped;
        restoreIfNeeded(idxA, A);
        restoreIfNeeded(idxB, B);
        break;
    }

    default:
        break;
    }
}

void ImageDeduplicateWindow::markRelatedPairsValidState(const FileEntry& file,shared_ptr<PairInfo> currentPair, bool valid, QVector<int>* changedRows)
{
    // Find the subscript of "Current pair", which is used to record the reason for Invalid (you can skip it when you click on the Invalid item)
    int causeIndex = -1;
    for (int i = 0; i < (int)m_pairs.size(); ++i) {
        if (m_pairs[i] == currentPair) { causeIndex = i; break; }
    }

    for (int i = 0; i < (int)m_pairs.size(); ++i) {
        shared_ptr<PairInfo> pair = m_pairs[i];
        // Skip current pair
        if (!pair || pair == currentPair) continue;

        // Cross-border protection: see the same description in applyActionToPair
        if (pair->idxA < 0 || pair->idxA >= (int)m_files.size()
            || pair->idxB < 0 || pair->idxB >= (int)m_files.size())
            continue;

        std::lock_guard<std::mutex> lkState(pair->stateMutex);
        FileEntry& pairFileA = m_files[pair->idxA];
        FileEntry& pairFileB = m_files[pair->idxB];

        /*
         * Log "This line has really changed".
         * The caller therefore only refreshes these rows, rather than rebuilding the entire table - 35,000 pairs of sessions
         * Rebuilding the entire table costs O(N) every time you click the button.
         */
        const PairState before = pair->state;
        /*
         * The overlay bits are also compared to: the invalid pair Skipped / Removed* [do not change state],
         * Set only invalidMask. If there were only state, these lines would not go into changedRows,
         * The list still shows "Skipped", but cannot see "Skipped + InvalidB" - reported by the user
         * "Composite status is not displayed" is this.
         */
        const quint8 beforeMask = pair->invalidMask;

        if(!valid){
            /*
             * Failure: Remember "Which side is missing" (invalidMask, remember for all state - see
             * Description in pairstate_math.h), Pending is also downgraded to Invalid*,
             * In this way, when clicked, it will jump back to the pair that caused the accident.
             * The pair that has been judged to be Skipped / Removed* [not] changed to state:
             * Its user decision is still there, but "this side is gone" needs to be remembered separately.
             */
            if (&pairFileA == &file) {
                pair->invalidMask = quint8(pair->invalidMask | SideBitA);
                if (pair->state == PairState::Pending) {
                    pair->state = PairState::InvalidA;
                }
                if (pair->state == PairState::InvalidB) {
                    pair->state = PairState::InvalidBoth;
                }
                if (causeIndex >= 0)
                    pair->invalidCauseForA = causeIndex + 1;   // Save subscript +1, 0 means none
            }
            else if(&pairFileB == &file){
                pair->invalidMask = quint8(pair->invalidMask | SideBitB);
                if (pair->state == PairState::Pending) {
                    pair->state = PairState::InvalidB;
                }
                if (pair->state == PairState::InvalidA) {
                    pair->state = PairState::InvalidBoth;
                }
                if (causeIndex >= 0)
                    pair->invalidCauseForB = causeIndex + 1;
            }
        }
        else if(valid){
            // The file was recovered: clear the invalid bit and downgrade/restore the Invalid status
            if (&pairFileA == &file) {
                pair->invalidMask = quint8(pair->invalidMask & ~SideBitA);
                if (pair->state == PairState::InvalidBoth) {
                    pair->state = PairState::InvalidB;
                }
                if (pair->state == PairState::InvalidA) {
                    promoteInvalidState(pair->state, pair->removedMask);
                }
                pair->invalidCauseForA = 0;
            }
            else if(&pairFileB == &file){
                pair->invalidMask = quint8(pair->invalidMask & ~SideBitB);
                if (pair->state == PairState::InvalidBoth) {
                    pair->state = PairState::InvalidA;
                }
                if (pair->state == PairState::InvalidB) {
                    promoteInvalidState(pair->state, pair->removedMask);
                }
                pair->invalidCauseForB = 0;
            }
        }

        if (changedRows && (pair->state != before || pair->invalidMask != beforeMask))
            changedRows->push_back(i);
    }
}

/* ==================================================================
 * Asynchronous file movement (background serial execution)
 * ================================================================== */

namespace {

/*
 * rename with backoff retry.
 *
 * Most of these failures on Windows are sharing conflicts (ERROR_SHARING_VIOLATION=32):
 * The display image/thumbnail/prefetch thread is opening this image, and QFile of Qt is opened without
 * FILE_SHARE_DELETE, MoveFile will definitely fail. But reading pictures is short-lived,
 * It usually takes a few tens of milliseconds to back off and try again.
 *
 * Only transient errors such as "occupied" will be retried; path does not exist/disk is full/no permission to retry is meaningless.
 */
bool renameWithRetryOnSharing(const QString &from, const QString &to, DWORD *lastErrOut)
{
    DWORD lastErr = 0;
    const int delaysMs[] = {0, 50, 150, 400};
    const int attempts = int(sizeof(delaysMs) / sizeof(delaysMs[0]));

    for (int attempt = 0; attempt < attempts; ++attempt) {
        if (attempt > 0)
            QThread::msleep(static_cast<unsigned long>(delaysMs[attempt]));
        if (QFile::rename(from, to)) {
            if (lastErrOut) *lastErrOut = 0;
            return true;
        }

        lastErr = ::GetLastError();
        if (lastErr != ERROR_SHARING_VIOLATION
            && lastErr != ERROR_ACCESS_DENIED
            && lastErr != ERROR_LOCK_VIOLATION) {
            break;
        }
    }

    if (lastErrOut) *lastErrOut = lastErr;
    return false;
}

/*
 * Translate a rename failure into a reason that humans can understand.
 *
 * Why do we need to do it separately: QFile::rename When it fails, Qt only gives a Boolean value. In the past, this was written to death.
 * "Move failed: from -> to", so "why it failed" will always be a mystery (the user is
 * Asking with this log in mind). Fill in the system error code here and check again whether the source file can be opened——
 * If it cannot be opened, it is basically occupied by other threads (the display image/thumbnail is being read).
 */
QString describeRenameFailure(const QString &from, DWORD lastErr)
{
    QString detail;
    if (lastErr != 0) {
        detail = QStringLiteral("System error %1: %2")
                     .arg(lastErr)
                     .arg(qt_error_string(int(lastErr)));
    } else {
        detail = QStringLiteral("Didn't get system error code");
    }

    QFile probe(from);
    if (!probe.open(QIODevice::ReadOnly)) {
        detail += QStringLiteral(";The source file cannot be opened now (%1)").arg(probe.errorString());
    } else {
        probe.close();
        detail += QStringLiteral(";The source file is now readable (failure may be transient)");
    }
    return detail;
}

/*
 * Do a real "move to duplicate" on disk.
 * Only touches the string and file system, not any members - so it can run safely on the file operation thread.
 */
bool performMoveToDuplicateOnDisk(const QString &from, const QString &to, QString &err)
{
    if (!QFile::exists(from)) {
        err = QStringLiteral("Source file does not exist (may have been moved or deleted): %1").arg(from);
        return false;
    }

    QFileInfo toInfo(to);
    QDir dir;
    const QString toDir = toInfo.absolutePath();
    if (!dir.exists(toDir)) {
        if (!dir.mkpath(toDir)) {
            err = QStringLiteral("Unable to create directory: %1").arg(toDir);
            return false;
        }
    }

    /*
     * Try again renameWithRetryOnSharing: Rolling back after failing once will cause "click remove B"
     * But didn't move out" has become the norm.
     */
    DWORD lastErr = 0;
    if (!renameWithRetryOnSharing(from, to, &lastErr)) {
        err = QStringLiteral("Move failed: %1 -> %2(%3)")
                  .arg(from, to, describeRenameFailure(from, lastErr));
        return false;
    }
    return true;
}

/*
 * Perform an actual "restore from duplicate" on the disk.
 * When a file already exists in the target location, rename it first to make way for it (completely consistent with the original synchronization implementation behavior).
 * These renames are just logs, printed by the UI thread brought back by notes.
 */
bool performRestoreFromDuplicateOnDisk(const QString &from, const QString &to,
                                       QString &err, QStringList &notes)
{
    if (!QFile::exists(from)) {
        err = QStringLiteral("The file in duplicate does not exist (may have been moved or deleted): %1").arg(from);
        return false;
    }

    QFileInfo toInfo(to);
    QDir dir;
    const QString toDir = toInfo.dir().absolutePath();
    if (!dir.exists(toDir)) {
        if (!dir.mkpath(toDir)) {
            err = QStringLiteral("Unable to create directory: %1").arg(toDir);
            return false;
        }
    }

    // There is already a file in the target location: first change it to filename_1.ext to give way
    if (QFile::exists(to)) {
        const QString baseName = toInfo.baseName();
        const QString extension = toInfo.suffix();
        const QString pathWithoutExt = toInfo.dir().absolutePath() + "/" + baseName;

        int counter = 1;
        QString newPath;
        do {
            newPath = QString("%1_%2").arg(pathWithoutExt).arg(counter);
            if (!extension.isEmpty())
                newPath += "." + extension;
            counter++;
        } while (QFile::exists(newPath) && counter < 16384); // Prevent infinite loops

        if (counter >= 16384) {
            err = QStringLiteral("Too many conflicting files to recover: %1").arg(to);
            return false;
        }

        DWORD lastErr = 0;
        if (!renameWithRetryOnSharing(to, newPath, &lastErr)) {
            err = QStringLiteral("Failed to change name: %1 -> %2(%3)")
                      .arg(to, newPath, describeRenameFailure(to, lastErr));
            return false;
        }
        notes << QStringLiteral("Renamed existing file to avoid conflict: %1 → %2").arg(to, newPath);
    }

    DWORD lastErr = 0;
    if (!renameWithRetryOnSharing(from, to, &lastErr)) {
        err = QStringLiteral("Recovery failed: %1 -> %2(%3)")
                  .arg(from, to, describeRenameFailure(from, lastErr));
        return false;
    }
    return true;
}

} // namespace

bool ImageDeduplicateWindow::hasPendingFileOp(int fileIdx) const
{
    if (fileIdx < 0) return false;
    std::lock_guard<std::mutex> lk(m_fileOpMutex);
    return m_fileOpInFlight.count(fileIdx) > 0;
}

void ImageDeduplicateWindow::enqueueFileOp(const PendingFileOp &op)
{
    /*
     * Make a note of "There is still one operation in this pair that has not yet been settled."
     * Note separately from the queue itself: the queue only cares about files/paths, and "whether to move forward" is calculated according to pair
     * (remove both will add the same pair to the team twice, and both must come back to be considered complete).
     * Only read and write in UI thread, no additional locking is required.
     */
    if (op.pair)
        ++m_pairFileOpsInFlight[op.pair.get()];

    bool needStart = false;
    {
        std::lock_guard<std::mutex> lk(m_fileOpMutex);
        m_fileOpQueue.push_back(op);
        m_fileOpInFlight.insert(op.fileIdx);
        if (!op.to.isEmpty())
            m_fileOpReservedTargets.insert(op.to);
        if (!m_fileOpWorkerActive) {
            m_fileOpWorkerActive = true;
            needStart = true;
        }
    }

    if (!needStart) return;   // There is already an execution thread consuming the queue (single thread pool, serial)

    // Use FunctionRunnable instead of QThreadPool::start(lambda): consistent with other distribution methods in the file
    QPointer<ImageDeduplicateWindow> self(this);
    m_fileOpPool->start(new FunctionRunnable([self]() {
        if (!self) return;
        try {
            self->executeFileOps();
        } catch (...) {
            /*
             * executeFileOps has internally covered disk operations; being able to get here means that the queue segment threw it.
             * The "executor" mark must be reset, otherwise no one will ever consume subsequent file operations enqueued.
             */
            {
                std::lock_guard<std::mutex> lk(self->m_fileOpMutex);
                self->m_fileOpWorkerActive = false;
            }
            recordTaskException("executeFileOps", "unhandled exception");
        }
    }));
}

void ImageDeduplicateWindow::executeFileOps()
{
    for (;;) {
        PendingFileOp op;
        {
            std::lock_guard<std::mutex> lk(m_fileOpMutex);
            if (m_fileOpQueue.empty()) {
                /*
                 * The queue is empty, hand over the "executor" identity.
                 * Note that here is the lock-holding judgment + clearing the mark: if someone joins the team just after clearing,
                 * When enqueueFileOp sees active==false, it will start another execution thread.
                 * There will be no "work and no one to do it".
                 */
                m_fileOpWorkerActive = false;
                return;
            }
            op = m_fileOpQueue.front();
            m_fileOpQueue.pop_front();
        }

        bool ok = false;
        QString err;
        QStringList notes;

        try {
            if (op.restore)
                ok = performRestoreFromDuplicateOnDisk(op.from, op.to, err, notes);
            else
                ok = performMoveToDuplicateOnDisk(op.from, op.to, err);
        } catch (...) {
            ok = false;
            err = QStringLiteral("An unknown exception occurred while performing a file operation");
        }

        // The result (successful or not) is rolled back to the UI thread: both rollback and logging must be done in the UI thread
        QPointer<ImageDeduplicateWindow> self(this);
        QMetaObject::invokeMethod(this, [self, op, ok, err, notes]() {
            if (!self) return;
            self->handleFileOpResult(op, ok, err, notes);
        }, Qt::QueuedConnection);
    }
}

void ImageDeduplicateWindow::handleFileOpResult(const PendingFileOp &op, bool ok,
                                                const QString &err, const QStringList &notes)
{
    // Clear the en route mark/target route reservation first, regardless of success or failure, regardless of expiration or not
    {
        std::lock_guard<std::mutex> lk(m_fileOpMutex);
        m_fileOpInFlight.erase(op.fileIdx);
        if (!op.to.isEmpty())
            m_fileOpReservedTargets.erase(op.to);
    }

    for (const QString &n : std::as_const(notes))
        logDetail(QString("[%1] %2").arg(nowStr()).arg(n));

    /*
     * ===== Have the operations of this pair been finalized =====
     *
     * remove both will add two rename to the same pair. Both of them must come back to "advance".
     * Otherwise, you will advance based on the success of the first one, but you will have gone far after the second failure - it is the same disease again.
     */
    int leftForPair = -1;
    if (op.pair) {
        auto it = m_pairFileOpsInFlight.find(op.pair.get());
        if (it != m_pairFileOpsInFlight.end()) {
            if (--it.value() <= 0) {
                m_pairFileOpsInFlight.erase(it);
                leftForPair = 0;
            } else {
                leftForPair = it.value();
            }
        }
    }
    /*
     * Is it the pair of "hanging forward and waiting for the market to fall"?
     * Use shared_ptr to compare the objects themselves: the subscripts will change after the entire table is rearranged, but this pair is still the same object.
     */
    const bool isAwaitPair = (op.pair && m_awaitFileOpPair && op.pair == m_awaitFileOpPair);
    const bool awaitSettled = isAwaitPair && leftForPair == 0;
    const bool stillOnAwaitPair = awaitSettled
            && m_currentIndex >= 0 && m_currentIndex < (int)m_pairs.size()
            && m_pairs[m_currentIndex] == op.pair;
    if (awaitSettled)
        m_awaitFileOpPair.reset();

    /*
     * Failure prompt. The reason why lambda is drawn is because there are two failure exits that need to be taken:
     * · Really rolled back (the file is still in the same place);
     * · No rollback (the status is no longer optimistic, or the file is actually at the target location)——
     * That path used to be directly return in the middle of the function, and the prompt would be skipped entirely.
     */
    auto notifyAwaitFailure = [this, &op, awaitSettled, stillOnAwaitPair]() {
        if (!awaitSettled) return;

        const int idx = pairIndexOf(op.pair);
        const QString side = (op.pair && op.fileIdx == op.pair->idxB) ? QStringLiteral("B")
                                                                     : QStringLiteral("A");
        if (stillOnAwaitPair) {
            /*
             * Users also looked at this pair: error tone + bubble + log.
             * Emphasize "do not jump to the next pair", otherwise he will think that the click took effect.
             */
            dedupenv::playSound(DedupSound::Error);
            createFloatingLabel(this, QStringLiteral("Disk operation failed: did not jump to next pair, can retry or skip"));
            logLine(QString("[%1] [%2 failed] The %4 side of pair %3 has not been placed and has returned to the original state;"
                            "The view stays with this pair (does not jump to the next pair) - you can press again to try again,"
                            "Or press Q(jump)/next to skip")
                        .arg(nowStr(), op.restore ? QStringLiteral("restore") : QStringLiteral("move"))
                        .arg(idx).arg(side), true, 3);
        } else {
            logLine(QString("[%1] [%2 failed] The %4 side of pair %3 is not placed;"
                            "You are no longer in that pair. It has been returned to the pending state. You can see it when you go back to the top.")
                        .arg(nowStr(), op.restore ? QStringLiteral("restore") : QStringLiteral("move"))
                        .arg(idx).arg(side), true, 3);
        }
    };

    if (ok) {
        if (op.restore)
            logDetail(QString("[%1] Restored from duplicate: %2 → %3")
                        .arg(nowStr()).arg(op.from).arg(op.to), true);

        /*
         * The file has just been moved, and there may be two pairs waiting for it:
         * · The pair currently displayed;
         * · pending pair that has issued a switch but the display image has not yet appeared on the screen
         * (Typical: remove B and then automatically advance to the next pair, and the next pair happens to reference the file that was just moved).
         *
         * In the past, only the current pair was compensated here, so "the pair that automatically jumped after the action" would be added during the transfer.
         * If the image cannot be read, the prefetch will be given up immediately - no one will distribute it again after that.
         * The performance is that "a certain pair cannot be opened no matter what, and it will be fine again after cutting it away and coming back."
         */
        /*
         * The placement is successful: the operation of this pair is really effective, and you can now move on to the next Pending.
         *
         * Must be placed before reading cur/pending snapshot below - moving forward will change m_currentIndex,
         * The subsequent "replenishment display picture" must be based on the new current pair, otherwise the pair that has been turned over will be replenished.
         */
        if (awaitSettled && stillOnAwaitPair)
            advanceToNextPendingIfOn(op.pair);
        else if (awaitSettled)
            logDetail(QString("[%1] The file operation of this pair has been completed (the user is no longer in that pair and will not automatically advance)")
                        .arg(nowStr()));

        int cur = -1, pending = -1;
        {
            std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
            cur = m_currentIndex;
            pending = m_pendingDisplayIndex;
        }
        /*
         * Postponed 200ms Additional supplement: The prefetch task that failed during the transfer may just be finishing.
         * Its in-flight flag will cause immediate dispatch to be skipped (so no one will ever try again).
         * prepareDisplayPairAsync comes with built-in deduplication, and there is no cost in sending one more time.
         */
        auto scheduleRetry = [this](int idx, int epoch) {
            if (idx < 0) return;
            QTimer::singleShot(200, this, [this, idx, epoch]() {
                if (epoch != m_dataEpoch) return;
                QImage tmpA, tmpB;
                if (!getDisplayCache(idx, tmpA, tmpB))
                    prepareDisplayPairAsync(idx, epoch);
            });
        };
        scheduleRetry(pending, op.epoch);
        if (cur != pending)
            scheduleRetry(cur, op.epoch);

        /*
         * Completely repeat the second step of ownership change: the relocation has been physically settled, and now the original reservation can be transferred
         * Expelled into duplicate (registration see finalizeExactDuplicateOwnership).
         * epoch check + clearState clear double insurance: after data replacement, keepFileIdx is the old subscript,
         * Eviction must never be performed on a new data set.
         */
        if (op.restore && op.epoch == m_dataEpoch.load(std::memory_order_relaxed)) {
            auto itEvict = m_pendingEvictAfterRestore.constFind(op.fileIdx);
            if (itEvict != m_pendingEvictAfterRestore.constEnd()) {
                const int keepIdx = itEvict.value();
                m_pendingEvictAfterRestore.erase(itEvict);
                if (keepIdx >= 0 && keepIdx < (int)m_files.size()
                    && !m_files[keepIdx].inDuplicate) {
                    if (moveToDuplicate(keepIdx, nullptr)) {
                        logDetail(QStringLiteral("[%1] Full duplicate ownership change: %2 -> duplicate")
                                    .arg(nowStr(), m_files[keepIdx].originalPath));
                    } else {
                        logDetail(QStringLiteral("[%1] Complete duplicate ownership change failed (leave the status quo): %2")
                                    .arg(nowStr(), m_files[keepIdx].originalPath), true, 3);
                    }
                }
            }
        }
        return;
    }

    // Failure: After data replacement, the old subscript already points to another file. You can only use the log to inform you and cannot roll back.
    if (op.epoch != m_dataEpoch.load(std::memory_order_relaxed)) {
        logLine(QString("[%1] [File move failed] %2").arg(nowStr()).arg(err), true, 4);
        return;
    }
    if (op.fileIdx < 0 || op.fileIdx >= (int)m_files.size()) return;

    logLine(QString("[%1] [File move failed] %2").arg(nowStr()).arg(err), true, 4);

    /*
     * Physical relocation failed: Registration of "evict original reserved side" was abandoned (see finalizeExactDuplicateOwnership).
     * It would be better to keep both copies in place than to have the subset side trapped in duplicate and move the reserved side away at the same time.
     * (epoch will leave early if it does not match - in that case clearState has already cleared this table.)
     */
    m_pendingEvictAfterRestore.remove(op.fileIdx);

    /*
     * Use IWD_WITH_MMUTEX_SHARED() instead of bare shared_lock:
     * In case this path is processed in the context of "this thread already exclusively holds m_mutex"
     * (For example, an event loop is switched during an operation holding an exclusive lock). A naked lock will lock itself.
     * Depth guard will correctly skip locking.
     */
    IWD_WITH_MMUTEX_SHARED();
    FileEntry &file = m_files[op.fileIdx];

    /*
     * Only roll back when FileEntry is still in the state where we optimistically wrote.
     * If it does not match, it means that the user has performed a new operation later (the path has been rewritten by that operation).
     * That operation was the final intention - changing it back here would break it.
     */
    bool rolledBack = false;
    if (op.restore) {
        if (!file.inDuplicate && file.currentPath == op.to) {
            /*
             * Recovery failed. You cannot blindly write currentPath back to op.from:
             * When "remove -> restore" is continuous and both physical moves fail, op.from(=previous step
             * The duplicate target of move does not exist at all - the file has actually been lying in op.to (original path).
             * In the past, currentPath would be written as a non-existent path and concatenated inDuplicate=true,
             * This picture "picture cannot be displayed" from now on, the disk and the list are completely inconsistent.
             * Now the disk prevails: if op.from is still there, then roll back; if it is not there, it means the file is in op.to,
             * The fields are already consistent with the disk, nothing needs to be changed.
             */
            if (QFileInfo::exists(op.from)) {
                file.currentPath = op.from;
                file.inDuplicate = true;
            } else if (!QFileInfo::exists(op.to)) {
                logLine(QString("[%1] [File recovery failed] Neither the source nor the target is on the disk, stay optimistic: %2")
                            .arg(nowStr()).arg(QDir::toNativeSeparators(op.to)), true, 4);
            }
            rolledBack = true;
        }
    } else {
        if (file.inDuplicate && file.currentPath == op.to) {
            /*
             * Same as above: op.from is gone (the file was deleted externally/touched by other sessions), don’t change it.
             * currentPath points to a new location that does not exist, remains optimistic and logs.
             */
            if (QFileInfo::exists(op.from)) {
                file.currentPath = op.from;
                file.inDuplicate = false;
            } else {
                logLine(QString("[%1] [File move failed] The source is not on the disk either, stay optimistic: %2")
                            .arg(nowStr()).arg(QDir::toNativeSeparators(op.to)), true, 4);
            }
            rolledBack = true;
        }
    }
    if (!rolledBack) {
        // The status is no longer the optimistic value (the user has moved it again later) or the file is actually already at the target location: no rollback is performed,
        // But "it didn't move this time" still needs to be told to the user - especially the pair that has been suspended from moving forward.
        notifyAwaitFailure();
        return;
    }

    /*
     * pair status rollback + undo associated effects.
     * Failure of physical movement means "the file is actually still where it is", then:
     * - Removal failed -> This pair cannot be regarded as processed, other pair that became Invalid due to it must also be restored;
     * - Recovery failed -> The file is still in duplicate, and other pair that references it should still be Invalid.
     * Note that "where the file is" has nothing to do with the status of pair itself, so the correction of the Invalid mark is
     * op.pair is executed when it exists, regardless of whether the status is rolled back or not.
     */
    if (op.pair) {
        bool stateRolled = false;
        if (op.optimisticState >= 0 && op.rollbackState >= 0) {
            std::lock_guard<std::mutex> lkState(op.pair->stateMutex);
            if (static_cast<int>(op.pair->state) == op.optimisticState) {
                op.pair->state = static_cast<PairState>(op.rollbackState);
                stateRolled = true;
            }
        }
        markRelatedPairsValidState(file, op.pair, op.restore ? false : true);
        if (stateRolled)
            logDetail(QString("[%1] The pair state has been rolled back (the move has not taken effect)").arg(nowStr()), true);
    }

    // Let the list immediately display the status after rollback (the depth has been registered by the macro above, here it is shared holding)
    {
        std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
        finalizePairStateChange(DuplicatePairListView::ScrollNever);
    }

    /*
     * ===== Failure: Do not move forward, stay in this pair and let the user try again or skip =====
     *
     * In the past, only the state was rolled back, but the user was findNextPending as early as the moment remove
     * Brought to the next pair - that pair rolled back to Pending but stayed at the top of the list,
     * It looks like "next pending skipped it".
     * Now the progress is originally hung on the file operation, and the failure stops here: error sound + a log indicating the way out.
     */
    notifyAwaitFailure();
}

bool ImageDeduplicateWindow::moveToDuplicate(int fileIdx, std::shared_ptr<PairInfo> ctxPair,
                                             int optimisticState, int rollbackState)
{
    if (fileIdx < 0 || fileIdx >= (int)m_files.size()) return false;
    FileEntry &file = m_files[fileIdx];

    if (file.currentPath.isEmpty()) return false;

    // Already in duplicate (or already queued to move in), no need to move again
    if (file.inDuplicate) return true;

    /*
     * Delayed execution mode (import finishing):
     * Here [registration only] "This session has determined that this file needs to be removed", neither checking the disk nor changing currentPath.
     *
     * Why not change the currentPath: window and use this path to read pictures for users to see (previous review,
     * Display image cache, thumbnail), the file is indeed still in place on the disk - change it to duplicate/ in advance
     * False paths will make all image reading paths fail.
     * The meaning of inDuplicate here is reduced to "this session has already processed it": file level manual/batch
     * Deduplication will not repeat the action on the same file, and batch decision-making will skip it (see on_btn_auto_rm_clicked).
     */
    if (m_fileOpMode == FileOpMode::Deferred) {
        file.inDuplicate = true;
        return true;
    }

    /*
     * Check the disk only when there is no operation in progress.
     * If there are operations in progress, it means that the path of this file is being pushed by the queue, and the disk status may lag behind the optimistic status of file——
     * At this time, FileEntry must be trusted (such as the continuous operation of "moving in first and then restoring back",
     * The file on the disk has not been moved, but the queue has been queued for two steps. If you check the disk again, it will be misjudged as "the file is missing").
     */
    if (!hasPendingFileOp(fileIdx) && !QFile::exists(file.currentPath)) {
        /*
         * There is no file on the path: it may have been moved elsewhere, or it may have been manually deleted by the user.
         * Keep the original semantics - this is not a failure (the caller drops the state accordingly),
         * Otherwise, there will be a frozen state of "I clicked Remove B but the pair is still Pending, and the picture is no longer there".
         *
         * But FileEntry must be aligned accordingly: the caller will complete the pair as Removed* and
         * Brother benchmarking is invalid, and if inDuplicate=false, currentPath is maintained here, point to
         * A path that does not exist is "the status says it has been removed and the field says the file is still there",
         * The subsequent live judgment/matching/recovery was all messed up. Mark it as "disposed" (= not in the workspace).
         */
        file.inDuplicate = true;
        return true;
    }

    QFileInfo fileInfo(file.currentPath);
    const QString fileName = fileInfo.fileName();
    const QString baseName = fileInfo.baseName();
    const QString suffix = fileInfo.completeSuffix();

    // Target path: duplicate/ in the original directory (same as the original)
    QFileInfo origInfo(file.originalPath);
    const QString dupDir = origInfo.absolutePath() + "/duplicate";

    /*
     * Generate unique file names.
     * In addition to those that already exist on the disk, we must also avoid paths that are "already scheduled by operations in progress" ——
     * The files haven't actually been moved yet. Just checking the disk will cause the two files to calculate the same target name.
     */
    QString targetPath = dupDir + "/" + fileName;
    {
        std::lock_guard<std::mutex> lkOp(m_fileOpMutex);
        int counter = 1;
        while (QFile::exists(targetPath) || m_fileOpReservedTargets.count(targetPath) > 0) {
            targetPath = dupDir + "/" + baseName + "_" + QString::number(counter++) + "." + suffix;
        }
    }

    PendingFileOp op;
    op.fileIdx = fileIdx;
    op.from = file.currentPath;
    op.to = targetPath;
    op.restore = false;
    op.epoch = m_dataEpoch.load(std::memory_order_relaxed);
    op.pair = ctxPair;
    op.optimisticState = optimisticState;
    op.rollbackState = rollbackState;

    // Optimistic update: Let FileEntry point to the target location first, and then join the team (you must see "already moved" in subsequent decisions)
    file.currentPath = targetPath;
    file.inDuplicate = true;
    enqueueFileOp(op);
    return true;
}

bool ImageDeduplicateWindow::restoreFromDuplicate(int fileIdx, std::shared_ptr<PairInfo> ctxPair,
                                                  int optimisticState, int rollbackState)
{
    if (fileIdx < 0 || fileIdx >= (int)m_files.size()) return false;
    FileEntry &file = m_files[fileIdx];

    if (file.currentPath.isEmpty()) return false;

    // It is no longer in duplicate (or has been queued for restoration), and does not need to be restored.
    if (!file.inDuplicate) return true;

    /*
     * Delayed execution mode (import finishing):
     * The moveToDuplicate above is only marked as "removed" and the disk has no action.
     * So recovery means clearing this mark, and queuing is not required (and not allowed).
     */
    if (m_fileOpMode == FileOpMode::Deferred) {
        file.inDuplicate = false;
        return true;
    }

    /*
     * Deliberately [not] check the disk here - when there is an operation in progress, the file may not have actually been moved into duplicate,
     * When there is no operation in progress, even if the file is not in the expected location, the background should be discovered and an error reported (clearer than silent skipping).
     * The queue is FIFO, and recovery must be executed after that move.
     */
    const QString originalPath = file.originalPath.isEmpty() ? file.currentPath : file.originalPath;

    PendingFileOp op;
    op.fileIdx = fileIdx;
    op.from = file.currentPath;
    op.to = originalPath;
    op.restore = true;
    op.epoch = m_dataEpoch.load(std::memory_order_relaxed);
    op.pair = ctxPair;
    op.optimisticState = optimisticState;
    op.rollbackState = rollbackState;

    file.currentPath = originalPath;
    file.inDuplicate = false;
    enqueueFileOp(op);
    return true;
}

void ImageDeduplicateWindow::writeDetailedLog(const QString &line, int level)
{
    if (m_sessionLogPath.isEmpty())
        return;
    QMutexLocker lock(&m_sessionLogMutex);
    QFile f(m_sessionLogPath);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Append))
        return;
    if (f.size() > 64 * 1024 * 1024)
        return;   // do not fill the RAM disk
    const QString stamp = QTime::currentTime().toString(QStringLiteral("HH:mm:ss.zzz"));
    f.write(QStringLiteral("[%1][%2] %3\n").arg(stamp).arg(level).arg(line).toUtf8());
}

void ImageDeduplicateWindow::appendPanelLog(const QString &line)
{
    if (!ui.pte_log)
        return;
    ui.pte_log->appendPlainText(line);
    QScrollBar *bar = ui.pte_log->verticalScrollBar();
    if (bar)
        bar->setValue(bar->maximum());
}

void ImageDeduplicateWindow::openSessionLog(const QString &tag)
{
    const QString base = dedupenv::logDir();
    QString path;
    if (!base.isEmpty()) {
        const QString dir = base + QStringLiteral("/dedup_window");
        if (QDir().mkpath(dir)) {
            path = dir + QStringLiteral("/dedup_%1_%2.log")
                            .arg(tag, QDateTime::currentDateTime().toString(
                                          QStringLiteral("yyyyMMdd_HHmmss_zzz")));
        }
    }
    {
        QMutexLocker lock(&m_sessionLogMutex);
        m_sessionLogPath = path;
        if (!path.isEmpty()) {
            QFile f(path);
            if (f.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
                f.write(QStringLiteral("=== image deduplicate window log  %1  (%2) ===\n")
                            .arg(QDateTime::currentDateTime().toString(
                                     QStringLiteral("yyyy-MM-dd HH:mm:ss")), tag)
                            .toUtf8());
            }
        }
    }
    if (ui.pte_log)
        ui.pte_log->clear();
    if (!path.isEmpty())
        appendPanelLog(QStringLiteral("Detailed log: %1").arg(QDir::toNativeSeparators(path)));
}

void ImageDeduplicateWindow::logLine(const QString &s, bool isAuto, int level)
{
    QString line = isAuto ? QStringLiteral("[auto] %1").arg(s) : s;
    if (QThread::currentThread() != this->thread()) {
        QMetaObject::invokeMethod(this, [this, line, level]() {
            writeDetailedLog(line, level);
            appendPanelLog(sanitizePanelLogLine(line));
            emit logMessage(line, level);
        }, Qt::QueuedConnection);
        return;
    }
    writeDetailedLog(line, level);
    appendPanelLog(sanitizePanelLogLine(line));
    /*
     * Detailed line still emitted for external consumers; level is aligned with
     * LogWidget::Level: 0 Info / 1 Detail / 2 Good / 3 Warning / 4 Error.
     */
    emit logMessage(line, level);
}

void ImageDeduplicateWindow::logDetail(const QString &s, bool isAuto, int level)
{
    QString line = isAuto ? QStringLiteral("[auto] %1").arg(s) : s;
    if (QThread::currentThread() != this->thread()) {
        QMetaObject::invokeMethod(this, [this, line, level]() {
            writeDetailedLog(line, level);
            if (level >= 3)
                appendPanelLog(sanitizePanelLogLine(line));
            emit logMessage(line, level);
        }, Qt::QueuedConnection);
        return;
    }
    writeDetailedLog(line, level);
    if (level >= 3)   // warnings/errors always surface in the panel
        appendPanelLog(sanitizePanelLogLine(line));
    emit logMessage(line, level);
}

///////////////////////////
// UI slots
///////////////////////////

void ImageDeduplicateWindow::showNoMorePairs()
{
    /*
     * Note: [No] "complete repeat attribution ending" will be done here.
     *
     * "All pair have been processed" only means that there is no Pending in the list for the time being, and it does not mean that the user's
     * The deduplication work is over - he may also look back at (previous), filter and clean up a certain picture,
     * Or change your mind about a certain directory. Once the ending is passed (m_autoDupFinalized), it will not be counted again.
     * Finalizing the decision in advance will throw away all the results of subsequent operations.
     * The ending is uniformly placed when the window closes/enters the next round, see finalizeExactDuplicateOwnership().
     */

    // All pair have been processed: m_currentIndex stopped at an out-of-bounds position (== m_pairs.size()),
    // In this way, click previous to return to the last group. The list will uncheck and scroll to the bottom.
    // The caller must already hold currentIndexMutex.
    m_currentIndex = (int)m_pairs.size();
    m_pendingDisplayIndex = -1;
    m_pendingDisplayEpoch = -1;
    /*
     * These states must be reset together, otherwise the next time paint will reset "No more pairs" to
     * "A · pair N / M" (onDisplayImagePainted uses m_displayPairNumber/Total to spell the corner mark):
     * · m_switchInfoPending=false -> Don’t wait for this switch to finish;
     * · unavailable/loading=false -> The corner mark no longer adds "Picture cannot be displayed/loading";
     * · m_displayPairTotal=0 -> let onDisplayImagePainted
     * `if (m_display && m_displayPairTotal > 0)` is not established directly, and the subscript remains empty.
     * The title will be changed to "A 0" by updateWindowTitleAndBackground (0 pairs remaining), which is correct.
     */
    m_switchInfoPending = false;
    m_currentPairImageUnavailable = false;
    m_currentPairImageLoading = false;
    m_displayPairNumber = 0;
    m_displayPairTotal = 0;
    m_pixA = QPixmap();
    m_pixB = QPixmap();
    if (m_display) {
        m_awaitingPaintSerial = m_display->setPixmap(QPixmap());
        m_display->setStatusBadge(QString());   // There is no current, right, don’t leave the corner mark to confuse people.
    }
    setPairLoadingHint(QString());
    setWindowTitle("No more pairs");
    syncPairListSelectionNoLock();
}

void ImageDeduplicateWindow::on_btn_previous_clicked()
{
    goToPreviousPair();
}


/* Action name (log/time-consuming guide call) */
static QString actionName(ActionRecord::Type type)
{
    switch (type) {
    case ActionRecord::RemoveA:    return QStringLiteral("remove A");
    case ActionRecord::RemoveB:    return QStringLiteral("remove B");
    case ActionRecord::RemoveBoth: return QStringLiteral("remove both");
    case ActionRecord::Skip:       return QStringLiteral("jump");
    default:                       return QStringLiteral("none");
    }
}

bool ImageDeduplicateWindow::blockedByFolderDecision(const QString &what)
{
    if (!m_waitingFolderDecision)
        return false;
    createFloatingLabel(this, QStringLiteral("Please complete the directory selection first (Folder Compare)"));
    logDetail(QStringLiteral("[%1] Directory direction is not determined, ignore %2 (please select Folder Compare first)")
                .arg(nowStr(), what));
    return true;
}

/* ==================== Image pair right-click menu ==================== */

namespace {

/* The native QMenu has only one line: "Why can't you click" directly spelled in the following brackets */
QString withWhy(const QString &text, const QString &why)
{
    return why.isEmpty() ? text : QStringLiteral("%1  (%2)").arg(text, why);
}

} // namespace

int ImageDeduplicateWindow::indexOfPairPointer(const std::shared_ptr<PairInfo> &p)
{
    if (!p) return -1;
    std::shared_lock<std::shared_mutex> lk(m_mutex);
    for (int i = 0; i < (int)m_pairs.size(); ++i) {
        if (m_pairs[i] == p) return i;
    }
    return -1;
}

QVector<int> ImageDeduplicateWindow::indicesOfPairPointers(
    const QVector<std::shared_ptr<PairInfo>> &ps)
{
    QVector<int> out;
    if (ps.isEmpty()) return out;

    /*
     * First collect the pointers to be checked, and then traverse m_pairs to establish mapping - the batch menu may have hundreds of items.
     * Each linear scan of 35k pairs is a square level overhead. The pointer collection is only used for search and deduplication.
     */
    QSet<const PairInfo *> want;
    for (const auto &p : ps) {
        if (p) want.insert(p.get());
    }
    if (want.isEmpty()) return out;

    std::shared_lock<std::shared_mutex> lk(m_mutex);
    out.reserve(want.size());
    for (int i = 0; i < (int)m_pairs.size() && !want.isEmpty(); ++i) {
        const auto &p = m_pairs[i];
        if (p && want.remove(p.get()))
            out.push_back(i);
    }
    return out;
}

ImageDeduplicateWindow::PairMenuCtx
ImageDeduplicateWindow::collectPairMenuCtx(int pairIndex, const QVector<int> &multiTargets)
{
    PairMenuCtx c;

    std::shared_lock<std::shared_mutex> lk(m_mutex);
    MMutexScope mScope(g_iwdMMutexDepth);
    std::lock_guard<std::mutex> lkIndex(currentIndexMutex);

    c.index         = (pairIndex < 0) ? m_currentIndex : pairIndex;
    c.inFilter      = m_filter.active;
    c.waitingFolder = m_waitingFolderDecision;
    c.filterSupported = (m_fileOpMode != FileOpMode::Deferred);

    if (c.index < 0 || c.index >= (int)m_pairs.size() || !m_pairs[c.index]) {
        c.index = -1;
        return c;
    }

    const std::shared_ptr<PairInfo> &p = m_pairs[c.index];
    {
        std::lock_guard<std::mutex> lkState(p->stateMutex);
        c.state = int(p->state);
        c.invalidMask = int(p->invalidMask);
        c.pathA = (p->idxA >= 0 && p->idxA < (int)m_files.size()) ? m_files[p->idxA].currentPath : QString();
        c.pathB = (p->idxB >= 0 && p->idxB < (int)m_files.size()) ? m_files[p->idxB].currentPath : QString();
        c.cause = p->invalidCauseForA - 1;
        if (p->idxA >= 0 && p->idxA < (int)m_files.size()) {
            c.hasA  = !m_files[p->idxA].currentPath.isEmpty();
            c.aGone = m_files[p->idxA].inDuplicate;
        }
        if (p->idxB >= 0 && p->idxB < (int)m_files.size()) {
            c.hasB  = !m_files[p->idxB].currentPath.isEmpty();
            c.bGone = m_files[p->idxB].inDuplicate;
        }
        /*
         * Can it be "restored to Pending": Only if this pair has deleted pictures (or has not been involved in the invalidation in the first place) can there be anything to undo.
         * Pure failure (one's own superposition bit is 0) recovery is equivalent to taking the decision for other pairs, and they are all rejected.
         * Must be counted in the lock - removedMask and state are a pair of fields protected by the same lock.
         */
        const quint8 own = ownRemovalBits(p->state, p->removedMask);
        c.ownRemovedA = (own & SideBitA) != 0;
        c.ownRemovedB = (own & SideBitB) != 0;
        c.causeA = (p->invalidCauseForA > 0) ? p->invalidCauseForA - 1 : -1;
        c.causeB = (p->invalidCauseForB > 0) ? p->invalidCauseForB - 1 : -1;
        c.canRestore = (own != 0) || !isInvalidPairState(p->state);
    }
    if (c.causeA < 0 || c.causeA >= (int)m_pairs.size()) c.causeA = -1;
    if (c.causeB < 0 || c.causeB >= (int)m_pairs.size()) c.causeB = -1;

    auto dirOf = [](const QString &path) -> QString {
        if (path.isEmpty()) return QString();
        return QDir::cleanPath(QFileInfo(path).absolutePath()).toLower();
    };
    c.dirA = dirOf(c.pathA);
    c.dirB = dirOf(c.pathB);
    c.nameDirA = c.dirA.isEmpty() ? QString() : QFileInfo(c.dirA).fileName();
    c.nameDirB = c.dirB.isEmpty() ? QString() : QFileInfo(c.dirB).fileName();

    c.invalid  = pairLooksInvalid(PairState(c.state), quint8(c.invalidMask));
    c.aAlive   = c.hasA && !c.aGone;
    c.bAlive   = c.hasB && !c.bGone;
    c.folderOk = !c.dirA.isEmpty() && !c.dirB.isEmpty() && c.dirA != c.dirB;

    c.targets = (multiTargets.size() > 1) ? multiTargets : QVector<int>{c.index};
    c.multi   = c.targets.size() > 1;

    /*
     * The subscript snapshot is for "menu content/usability"; only the pointer is recognized when the action is actually executed.
     * (See indexOfPairPointer - Menu exec(). The entire table may be rearranged in the background).
     */
    c.pair = p;
    c.pairTargets.reserve(c.targets.size());
    for (int idx : std::as_const(c.targets)) {
        if (idx >= 0 && idx < (int)m_pairs.size() && m_pairs[idx])
            c.pairTargets.push_back(m_pairs[idx]);
    }
    return c;
}

void ImageDeduplicateWindow::setupActionButtonContextMenus()
{
    /*
     * The right-click menu of each button only contains its own scope variant (not a big "everything" menu):
     * btn_rm_a -> Filter A / Remove A entire directory
     * btn_rm_b -> Filter B / Remove B Entire Catalog
     * btn_rm_both -> Filter A+B / Remove Both two directories
     *   btn_jmp     -> Jump This File / Jump These Folders
     * btn_next -> Jump to the next directory comparison area (directory deduplication mode)
     * btn_previous-> Jump to the previous directory comparison area (the direction going back)
     * The left-click semantics remain completely unchanged.
     *
     * The directory area jumps in both directions each have their own buttons: next only gives "next", previous only gives
     * "Previous". In the past, the right click of previous had both directions, which is the same as the right click of next.
     * The shortcut keys (Shift+←/→) are only written in tooltip, and the menu items are no longer marked.
     */
    struct Binding { QPushButton *btn; int role; QString hint; };
    const Binding bindings[] = {
        { ui.btn_rm_a,    0, QStringLiteral("Right click: Filter matches similar to A / Delete the entire directory of A") },
        { ui.btn_rm_b,    1, QStringLiteral("Right click: Filter matches similar to B / Delete the entire directory of B") },
        { ui.btn_rm_both, 2, QStringLiteral("Right click: Filter all pairs of A, B / delete these two directories") },
        { ui.btn_jmp,     3, QStringLiteral("Right click: Jump This File / Jump These Folders") },
        { ui.btn_next,    4, QStringLiteral("Jump to the next pair to be processed (pending) (→) Right click on \n: Jump to the next directory comparison area (Shift+→)") },
        { ui.btn_previous, 5, QStringLiteral("Return to the previous pair (you can review the processed ones) (←) Right click on \n: Jump to the last valid pair in the previous directory comparison area (Shift+←)") },
    };

    for (const Binding &b : bindings) {
        if (!b.btn) continue;
        b.btn->setContextMenuPolicy(Qt::CustomContextMenu);
        b.btn->setToolTip(b.hint);
        connect(b.btn, &QWidget::customContextMenuRequested, this,
                [this, btn = b.btn, role = b.role](const QPoint &pos) {
                    showPairButtonMenu(btn, role, btn->mapToGlobal(pos));
                });
    }
}

void ImageDeduplicateWindow::showPairButtonMenu(QWidget *button, int role,
                                               const QPoint &globalPos)
{
    const PairMenuCtx c = collectPairMenuCtx(/*pairIndex=*/-1, QVector<int>());
    if (c.index < 0)
        return;

    /* Reasons for interception of state actions */
    QString blocked;
    if (c.invalid)            blocked = QStringLiteral("This pair has expired. Changes should be made to the pair that caused it to expire.");
    else if (c.waitingFolder) blocked = QStringLiteral("Please complete the directory selection first (Folder Compare)");
    else if (c.inFilter)      blocked = QStringLiteral("The screening is in progress, please click finished to exit");

    /* Reason for interception of filtering class: Failed pairs can be screened (the picture is screened, not the status of the pair) */
    QString filterWhy;
    if (c.waitingFolder)         filterWhy = QStringLiteral("Please complete the directory selection first (Folder Compare)");
    else if (c.inFilter)         filterWhy = QStringLiteral("The screening is in progress, please click finished to exit");
    else if (!c.filterSupported) filterWhy = QStringLiteral("The current mode (import sorting / remove cover) does not support filtering");

    QString folderWhy = blocked;
    if (folderWhy.isEmpty() && !c.folderOk)
        folderWhy = QStringLiteral("The two pictures are in the same directory; no directory containment relation exists.");

    QVector<pairmenu::Section> sections;

    if (role == 4) {
        /*
         * Right click of btn_next: Jump to the next directory comparison area.
         * Only meaningful in directory deduplication (folder comparison) mode - pair in normal/import mode
         * There is no sorting by directory, so there is no way to talk about "region"; there is no concept of region in filtering.
         * While waiting for FolderCompare decision-making, m_pairs is still empty, collectPairMenuCtx
         * It’s already return in front, so there’s no need to stop here.
         */
        pairmenu::Section s1;
        pairmenu::Entry e;
        QString why;
        if (!isFolderCompareMode())
            why = QStringLiteral("Only available in directory deduplication (folder comparison) mode");
        else if (c.inFilter)
            why = QStringLiteral("The screening is in progress, please click finished to exit");
        e.text    = withWhy(QStringLiteral("Jump to the next directory comparison area"), why);
        e.enabled = why.isEmpty();
        e.trigger = [this]() { goToNextFolderRegionPair(); };
        s1.push_back(e);
        sections.push_back(s1);
    } else if (role == 5) {
        /*
         * Right click of btn_previous: only put the **backward** direction.
         *
         * The "next directory comparison area" already exists in the right click of btn_next (role 4), and there has been another
         * Copied a copy (also marked Shift+→), two entries for the same action - it is a repeated implementation,
         * Deleted. Only the action name is written in the menu, and the shortcut keys are placed in the button tooltip. There are no comments in the menu.
         */
        QString why;
        if (!isFolderCompareMode())
            why = QStringLiteral("Only available in directory deduplication (folder comparison) mode");
        else if (c.inFilter)
            why = QStringLiteral("The screening is in progress, please click finished to exit");

        pairmenu::Section s1;

        pairmenu::Entry e1;
        e1.text    = withWhy(QStringLiteral("Jump to the last valid pair in the previous directory comparison area"), why);
        e1.enabled = why.isEmpty();
        e1.trigger = [this]() { goToLastFolderRegionPair(); };
        s1.push_back(e1);

        sections.push_back(s1);
    } else if (role >= 0 && role <= 2) {
        QString why = filterWhy;
        /*
         * role 0 = btn_rm_a -> Filter A (anchor at A); role 1 -> Filter B; role 2 -> A+B.
         * Only the file path on the **anchor side** is required: images that have been moved into duplicate can still be filtered
         * (startSimilarityFilter does not delete anchor points repeatedly, but only cleans up similar versions that are still alive),
         * In the past, pressing aGone/bGone to disable it was equivalent to blocking this ability.
         */
        if (why.isEmpty() && (role == 0 || role == 2) && !c.hasA)
            why = QStringLiteral("There is no valid file on A side");
        if (why.isEmpty() && (role == 1 || role == 2) && !c.hasB)
            why = QStringLiteral("There is no valid file on B side");

        pairmenu::Section s1;
        pairmenu::Entry f;
        switch (role) {
        case 0:  f.text = QStringLiteral("Filter: All pairs similar to the picture A"); break;
        case 1:  f.text = QStringLiteral("Filter: All pairs similar to the picture B"); break;
        default: f.text = QStringLiteral("Filter: All pairs of A and B (the original pair is immediately remove both)"); break;
        }
        const std::shared_ptr<PairInfo> pPtr = c.pair;
        auto filteredRow = [this, pPtr](const QString &what) -> int {
            const int row = indexOfPairPointer(pPtr);
            if (row < 0)
                createFloatingLabel(this, what);
            return row;
        };
        if (role == 1) {
            f.trigger = [this, pPtr, filteredRow]() {
                const int row = filteredRow(QStringLiteral("This pair is no longer in the list, the filtering has been canceled"));
                if (row >= 0) startSimilarityFilter(row, FilterEntryMode::FilterFromB);
            };
        } else if (role == 2) {
            f.trigger = [this, pPtr, filteredRow]() {
                const int row = filteredRow(QStringLiteral("This pair is no longer in the list, the filtering has been canceled"));
                if (row >= 0) startSimilarityFilter(row, FilterEntryMode::FilterFromBoth);
            };
        } else {
            f.trigger = [this, pPtr, filteredRow]() {
                const int row = filteredRow(QStringLiteral("This pair is no longer in the list, the filtering has been canceled"));
                if (row >= 0) startSimilarityFilter(row, FilterEntryMode::FilterFromA);
            };
        }
        f.text = withWhy(f.text, why);
        f.enabled = why.isEmpty();
        s1.push_back(f);
        sections.push_back(s1);

        pairmenu::Section s2;
        pairmenu::Entry r;
        switch (role) {
        case 0:
            r.text = c.nameDirA.isEmpty()
                         ? QStringLiteral("Remove A Entire catalog")
                         : QStringLiteral("Remove A Entire catalog (%1)").arg(c.nameDirA);
            break;
        case 1:
            r.text = c.nameDirB.isEmpty()
                         ? QStringLiteral("Remove B Entire catalog")
                         : QStringLiteral("Remove B Entire catalog (%1)").arg(c.nameDirB);
            break;
        default:
            r.text = QStringLiteral("Remove Both two directories (%1 ↔ %2)")
                         .arg(c.nameDirA.isEmpty() ? QStringLiteral("?") : c.nameDirA,
                              c.nameDirB.isEmpty() ? QStringLiteral("?") : c.nameDirB);
            break;
        }
        const int side = (role == 1) ? 1 : (role == 2 ? 2 : 0);
        r.text = withWhy(r.text, folderWhy);
        r.enabled = folderWhy.isEmpty();
        r.trigger = [this, pPtr, side]() {
            const int row = indexOfPairPointer(pPtr);
            if (row < 0) {
                createFloatingLabel(this, QStringLiteral("This pair is no longer in the list, and the directory-level deletion has been cancelled."));
                return;
            }
            removeFolders(row, side);
        };
        s2.push_back(r);
        sections.push_back(s2);
    } else {
        pairmenu::Section s1;
        // The button menu always acts on the "current pair", and the anchor point is the one on the screen.
        const QString anchorTag = m_showingA ? QStringLiteral("(A)") : QStringLiteral("(B)");

        pairmenu::Entry jf;
        jf.text = withWhy(QStringLiteral("Jump This File %1").arg(anchorTag), blocked);
        jf.enabled = blocked.isEmpty();
        {
            const std::shared_ptr<PairInfo> pPtr = c.pair;
            jf.trigger = [this, pPtr]() {
                const int row = indexOfPairPointer(pPtr);
                if (row < 0) {
                    createFloatingLabel(this, QStringLiteral("This pair is no longer in the list, Jump has been cancelled."));
                    return;
                }
                jumpForPair(row, JumpScope::File);
            };
        }
        s1.push_back(jf);

        pairmenu::Entry j2;
        j2.text = withWhy(QStringLiteral("Jump These Two Files (A + B)"), blocked);
        j2.enabled = blocked.isEmpty();
        {
            const std::shared_ptr<PairInfo> pPtr = c.pair;
            j2.trigger = [this, pPtr]() {
                const int row = indexOfPairPointer(pPtr);
                if (row < 0) {
                    createFloatingLabel(this, QStringLiteral("This pair is no longer in the list, Jump has been cancelled."));
                    return;
                }
                jumpForPair(row, JumpScope::TwoFiles);
            };
        }
        s1.push_back(j2);

        pairmenu::Entry jd;
        jd.text = withWhy(QStringLiteral("Jump These Folders"), blocked);
        jd.enabled = blocked.isEmpty();
        {
            const std::shared_ptr<PairInfo> pPtr = c.pair;
            jd.trigger = [this, pPtr]() {
                const int row = indexOfPairPointer(pPtr);
                if (row < 0) {
                    createFloatingLabel(this, QStringLiteral("This pair is no longer in the list, Jump has been cancelled."));
                    return;
                }
                jumpForPair(row, JumpScope::Folders);
            };
        }
        s1.push_back(jd);
        sections.push_back(s1);
    }

    pairmenu::exec(button ? button : this, globalPos, sections);
}

void ImageDeduplicateWindow::onPairListContextMenuRequested(int pairIndex,
                                                          const QVector<int> &targets,
                                                          const QPoint &globalPos)
{
    showPairActionsMenu(pairIndex, targets, m_pairList, globalPos);
}

void ImageDeduplicateWindow::showPairActionsMenu(int pairIndex, const QVector<int> &multiTargets,
                                                QWidget *anchor, const QPoint &globalPos)
{
    const PairMenuCtx c = collectPairMenuCtx(pairIndex, multiTargets);
    if (c.index < 0)
        return;

    /*
     * Availability is judged by [each side], and failure is no longer one-size-fits-all.
     *
     * The failure of a pair (InvalidB) only means that the picture of B was moved by another pair, while A is still in the same place——
     * At this time "remove A" is a completely independent decision and should be allowed. The result is the composite state InvalidB + RemovedA.
     * Conversely InvalidA allows remove B. It is only disabled if "the side to be deleted is no longer there".
     */
    const bool aAlive = c.hasA && !c.aGone;
    const bool bAlive = c.hasB && !c.bGone;

    const QString baseBlocked = c.waitingFolder
                                    ? QStringLiteral("Please complete the directory selection first (Folder Compare)")
                                    : QString();

    auto sideWhy = [&](bool alive, const QString &side) -> QString {
        if (!baseBlocked.isEmpty()) return baseBlocked;
        if (!alive) return QStringLiteral("%1 side has entered duplicate").arg(side);
        return QString();
    };

    QString removeAWhy = sideWhy(aAlive, QStringLiteral("A"));
    if (removeAWhy.isEmpty() && c.inFilter)
        removeAWhy = QStringLiteral("The anchor points in the filter have been processed; if you want to change your mind, please exit finished and change the original pair.");

    QString removeBWhy = sideWhy(bAlive, QStringLiteral("B"));

    QString removeBothWhy = baseBlocked;
    if (removeBothWhy.isEmpty() && (!aAlive || !bAlive))
        removeBothWhy = QStringLiteral("One side is already in duplicate; there is no remaining pair to delete.");
    /*
     * In the filter, remove both and remove B are the same thing (deleted when the anchor point is entered),
     * So its availability depends on whether the other side is still there - not because the anchor side is already there.
     * After entering duplicate, disable this item, otherwise the user will find only
     * remove B can be clicked, but the s key at the bottom of the list can be used, and the two entrances do not match.
     */
    if (c.inFilter && removeBothWhy.isEmpty())
        removeBothWhy = removeBWhy;

    /*
     * Restoring can only undo the deleted pictures of [this pair]:
     * · There are overlay bits (or originally Removed-A/B/Both, Skipped, Pending)
     * -> Yes, press invalidMask to finish after recovery;
     * · Pure invalidation (no one of the pair has been deleted) -> You can only modify the pair that caused the problem, otherwise other people's remove will be revoked together.
     */
    QString restoreWhy = baseBlocked;
    if (restoreWhy.isEmpty() && !c.canRestore)
        restoreWhy = QStringLiteral("This pair was just implicated by another pair and became invalid. This pair has not deleted the picture. Please go to the pair that caused the incident to correct it.");

    /*
     * Filtering class: Failed pairs can be filtered - the image of the anchor point is filtered, not the status of the pair.
     * (User's original words: "Filter invalid pair" is a unique ability of the list menu)
     * The anchor picture** has been moved into duplicate** and can also be filtered: filter is used to "find all
     * Pairings similar to this picture", deleting or not will not affect this matter (see the description of addFilter).
     */
    QString filterWhy;
    if (c.waitingFolder)         filterWhy = QStringLiteral("Please complete the directory selection first (Folder Compare)");
    else if (c.inFilter)         filterWhy = QStringLiteral("The screening is in progress, please click finished to exit");
    else if (!c.filterSupported) filterWhy = QStringLiteral("The current mode (import sorting / remove cover) does not support filtering");

    /*
     * Actions such as "Entire Directory" are still prohibited in filtering: it will move hundreds or thousands of pictures together by directory.
     * The filter list is only "the pairs containing anchor points", and the two ranges do not match at all.
     * (The blocked above has been intentionally left blank under the filter, so I will add a separate sentence here)
     */
    QString folderWhy = baseBlocked;
    if (folderWhy.isEmpty() && c.inFilter)
        folderWhy = QStringLiteral("The screening is in progress, please click finished to exit");
    if (folderWhy.isEmpty() && !c.folderOk)
        folderWhy = QStringLiteral("The two pictures are in the same directory; no directory containment relation exists.");

    const QString scope = c.multi ? QStringLiteral("(all %1 pairs)").arg(c.targets.size())
                                  : QString();

    QVector<pairmenu::Section> sections;

    auto addPairAction = [&](pairmenu::Section &sec, const QString &text,
                             PairBatchAction act, const QString &why) {
        pairmenu::Entry e;
        e.text = text + scope;
        e.text = withWhy(e.text, why);
        e.enabled = why.isEmpty();
        const bool m = c.multi;
        /*
         * Only captures pointers, not subscripts: menu exec() is a nested event loop, the moment the menu item is clicked
         * m_pairs may have been rearranged by the background sortPairsFromIndex - the old subscript will point to another pair.
         */
        const QVector<std::shared_ptr<PairInfo>> tPtrs = c.pairTargets;
        const std::shared_ptr<PairInfo> pPtr = c.pair;
        e.trigger = [this, m, tPtrs, pPtr, act]() {
            if (m) {
                const QVector<int> rows = indicesOfPairPointers(tPtrs);
                if (rows.size() != tPtrs.size()) {
                    createFloatingLabel(this,
                        QStringLiteral("The list has changed (only the %2 pair remains in the %1 pair), and the operation has been cancelled.")
                            .arg(tPtrs.size()).arg(rows.size()));
                    logDetail(QStringLiteral("[%1] Right-click batch action cancellation: pair was removed from the list while the menu was open")
                                .arg(nowStr()), true);
                    return;
                }
                onPairListBatchAction(rows, static_cast<int>(act));
            } else {
                const int row = indexOfPairPointer(pPtr);
                if (row < 0) {
                    createFloatingLabel(this, QStringLiteral("This pair is no longer in the list and the operation has been cancelled."));
                    return;
                }
                onPairListPairAction(row, static_cast<int>(act));
            }
        };
        sec.push_back(e);
    };

    auto addFilter = [&](pairmenu::Section &sec, const QString &text, FilterEntryMode mode,
                         bool needA, bool needB) {
        QString why = filterWhy;
        /*
         * Anchors can be filtered as long as they still have a file path - **including the image that has been moved into duplicate**.
         *
         * The function of filter is to "list all matching pairs similar to this picture". The picture is removed and does not change what it has.
         * Similar picture; startSimilarityFilter will not repeatedly delete anchor points that are no longer there.
         * Only similar versions that are still alive are listed. Previously, press aGone/bGone to disable it.
         * It is equivalent to blocking the entire "screening of a deleted picture" on UI.
         *
         * needA/needB refers to the anchor point side: HasA==false only occurs when currentPath is empty (placeholder),
         * That kind of talent is really impossible to screen.
         */
        if (why.isEmpty() && needA && !c.hasA)
            why = QStringLiteral("There is no valid file on A side");
        if (why.isEmpty() && needB && !c.hasB)
            why = QStringLiteral("There is no valid file on B side");

        pairmenu::Entry e;
        e.text = withWhy(text, why);
        e.enabled = why.isEmpty();
        const std::shared_ptr<PairInfo> pPtr = c.pair;
        e.trigger = [this, pPtr, mode]() {
            const int row = indexOfPairPointer(pPtr);
            if (row < 0) {
                createFloatingLabel(this, QStringLiteral("This pair is no longer in the list, the filtering has been canceled"));
                return;
            }
            startSimilarityFilter(row, mode);
        };
        sec.push_back(e);
    };

    /* ---- 1) Side A: Remove A / Restore A / Jump to the pair that invalidated A ---- */
    {
        pairmenu::Section s;
        if (c.ownRemovedA) {
            /*
             * A was removed by THIS pair (valid RemovedA or composite InvalidB+RemovedA):
             * the menu slot becomes "Restore A" (brings this pair's own removal back).
             */
            pairmenu::Entry e;
            e.text = withWhy(QStringLiteral("Restore A") + scope, baseBlocked);
            e.enabled = baseBlocked.isEmpty();
            const QVector<std::shared_ptr<PairInfo>> tPtrs = c.pairTargets;
            const bool multi = c.multi;
            e.trigger = [this, tPtrs, multi]() {
                const QVector<int> rows = indicesOfPairPointers(tPtrs);
                if (rows.size() != tPtrs.size()) {
                    createFloatingLabel(this, QStringLiteral("The list has changed; the restore was cancelled."));
                    return;
                }
                if (multi) {
                    for (int row : rows) restoreRemovedSide(row, true);
                } else {
                    restoreRemovedSide(rows.first(), true);
                }
            };
            s.push_back(e);
        } else if ((c.invalidMask & SideBitA) != 0) {
            /*
             * A was invalidated by another pair: the menu slot becomes "Jump to the
             * pair that invalidated A". Only shown for sides actually invalidated this way.
             */
            pairmenu::Entry e;
            const bool hasCause = (c.causeA >= 0);
            const bool multiBlocked = c.multi;
            QString why = baseBlocked;
            if (why.isEmpty() && !hasCause)
                why = QStringLiteral("the pair that removed A cannot be found");
            if (why.isEmpty() && multiBlocked)
                why = QStringLiteral("single pair only");
            e.text = withWhy(hasCause
                                 ? QStringLiteral("Jump to the pair that invalidated A (pair %1)").arg(c.causeA)
                                 : QStringLiteral("Jump to the pair that invalidated A"),
                             why);
            e.enabled = why.isEmpty();
            const int k = c.causeA;
            e.trigger = [this, k]() {
                if (k < 0 || k >= (int)m_pairs.size()) return;
                std::shared_lock<std::shared_mutex> lk(m_mutex);
                std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
                if (k >= (int)m_pairs.size()) return;
                displayPairByIndex(k, m_dataEpoch);
            };
            s.push_back(e);
        } else {
            addPairAction(s, QStringLiteral("Remove A"), PairBatchAction::SetRemovedA, removeAWhy);
        }
        /* The anchor point is on the A side, so only A is required to have valid files (needA, needB) */
        addFilter(s, QStringLiteral("Filter: All pairs similar to the picture A"),
                  FilterEntryMode::FilterFromA, true, false);
        pairmenu::Entry e;
        e.text = withWhy(c.nameDirA.isEmpty()
                             ? QStringLiteral("Remove A Entire catalog")
                             : QStringLiteral("Remove A Entire catalog (%1)").arg(c.nameDirA),
                         folderWhy);
        e.enabled = folderWhy.isEmpty();
        {
            const std::shared_ptr<PairInfo> pPtr = c.pair;
            e.trigger = [this, pPtr]() {
                const int row = indexOfPairPointer(pPtr);
                if (row < 0) {
                    createFloatingLabel(this, QStringLiteral("This pair is no longer in the list, and the directory-level deletion has been cancelled."));
                    return;
                }
                removeFolders(row, 0);
            };
        }
        s.push_back(e);
        sections.push_back(s);
    }

    /* ---- 2) Side B: Remove B / Restore B / Jump to the pair that invalidated B ---- */
    {
        pairmenu::Section s;
        if (c.ownRemovedB) {
            pairmenu::Entry e;
            e.text = withWhy(QStringLiteral("Restore B") + scope, baseBlocked);
            e.enabled = baseBlocked.isEmpty();
            const QVector<std::shared_ptr<PairInfo>> tPtrs = c.pairTargets;
            const bool multi = c.multi;
            e.trigger = [this, tPtrs, multi]() {
                const QVector<int> rows = indicesOfPairPointers(tPtrs);
                if (rows.size() != tPtrs.size()) {
                    createFloatingLabel(this, QStringLiteral("The list has changed; the restore was cancelled."));
                    return;
                }
                if (multi) {
                    for (int row : rows) restoreRemovedSide(row, false);
                } else {
                    restoreRemovedSide(rows.first(), false);
                }
            };
            s.push_back(e);
        } else if ((c.invalidMask & SideBitB) != 0) {
            pairmenu::Entry e;
            const bool hasCause = (c.causeB >= 0);
            const bool multiBlocked = c.multi;
            QString why = baseBlocked;
            if (why.isEmpty() && !hasCause)
                why = QStringLiteral("the pair that removed B cannot be found");
            if (why.isEmpty() && multiBlocked)
                why = QStringLiteral("single pair only");
            e.text = withWhy(hasCause
                                 ? QStringLiteral("Jump to the pair that invalidated B (pair %1)").arg(c.causeB)
                                 : QStringLiteral("Jump to the pair that invalidated B"),
                             why);
            e.enabled = why.isEmpty();
            const int k = c.causeB;
            e.trigger = [this, k]() {
                if (k < 0 || k >= (int)m_pairs.size()) return;
                std::shared_lock<std::shared_mutex> lk(m_mutex);
                std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
                if (k >= (int)m_pairs.size()) return;
                displayPairByIndex(k, m_dataEpoch);
            };
            s.push_back(e);
        } else {
            addPairAction(s, QStringLiteral("Remove B"), PairBatchAction::SetRemovedB, removeBWhy);
        }
        /* The anchor point is on the B side */
        addFilter(s, QStringLiteral("Filter: All pairs similar to the picture B"),
                  FilterEntryMode::FilterFromB, false, true);
        pairmenu::Entry e;
        e.text = withWhy(c.nameDirB.isEmpty()
                             ? QStringLiteral("Remove B Entire catalog")
                             : QStringLiteral("Remove B Entire catalog (%1)").arg(c.nameDirB),
                         folderWhy);
        e.enabled = folderWhy.isEmpty();
        {
            const std::shared_ptr<PairInfo> pPtr = c.pair;
            e.trigger = [this, pPtr]() {
                const int row = indexOfPairPointer(pPtr);
                if (row < 0) {
                    createFloatingLabel(this, QStringLiteral("This pair is no longer in the list, and the directory-level deletion has been cancelled."));
                    return;
                }
                removeFolders(row, 1);
            };
        }
        s.push_back(e);
        sections.push_back(s);
    }

    /* ---- 3) Remove Both ---- */
    {
        pairmenu::Section s;
        addPairAction(s, QStringLiteral("Remove Both"), PairBatchAction::SetRemovedBoth, removeBothWhy);
        addFilter(s, QStringLiteral("Filter: All pairs of A and B (the original pair is immediately remove both)"),
                  FilterEntryMode::FilterFromBoth, true, true);
        pairmenu::Entry e;
        e.text = withWhy(QStringLiteral("Remove Both two directories (%1 ↔ %2)")
                             .arg(c.nameDirA.isEmpty() ? QStringLiteral("?") : c.nameDirA,
                                  c.nameDirB.isEmpty() ? QStringLiteral("?") : c.nameDirB),
                         folderWhy);
        e.enabled = folderWhy.isEmpty();
        {
            const std::shared_ptr<PairInfo> pPtr = c.pair;
            e.trigger = [this, pPtr]() {
                const int row = indexOfPairPointer(pPtr);
                if (row < 0) {
                    createFloatingLabel(this, QStringLiteral("This pair is no longer in the list, and the directory-level deletion has been cancelled."));
                    return;
                }
                removeFolders(row, 2);
            };
        }
        s.push_back(e);
        sections.push_back(s);
    }

    /* ---- 4) Jump ---- */
    {
        pairmenu::Section s;

        /*
         * The pairs selected by Jump Pendings: are usually marked as Pending as Skipped;
         * Already remove is correct [not a single file is moved].
         *
         * It is a replacement for the original "Skip this pair (jump)" and "Jump This File":
         * - The former will also apply RemovedA/B to Skip in batch mode, while the Skip branch will
         * Moving files that have been moved into duplicate back - is equivalent to erasing the previous remove decision;
         * - The latter can only jump by pressing "a certain picture". If you want to skip the pairs at hand, you have to switch pictures back and forth.
         * Now select the entire section -> right click -> Jump Pendings, all in one go.
         */
        /*
         * The "skip" filter for Jump: is still not available in the filter. Use the button (jmp) to go to filterApplyAction,
         * That path will avoid restoreIfNeeded; the menu jumpForPair will avoid the deleted side
         * Moved back from duplicate.
         */
        /*
         * Jump Pendings only works on the lines selected by the user, so it can also be used under filtering.
         * In normal mode, it only changes the status and does not move files (only touches Pending);
         * In filtering mode, it will move the deleted side of the pair back and mark it Skipped - that is "replace the deleted pair"
         * The only correct way to change it to jumped is to see filterBatchAction (Skip).
         * Jump These Files/Folders will be circled outside the filtered collection by "Include this picture/these two directories".
         * Still disabled under filtering.
         */
        QString jumpPendingWhy = baseBlocked;
        /*
         * Invalidation in filtering is normal (the anchor point is deleted when entering), and you cannot ban it by saying "this pair has expired":
         * Jump Pendings in the filter will go to filterBatchAction (Skip) - undo this deleted pair
         * That side is marked Skipped, which is exactly the operation required to "change the deleted pair to jumped".
         */
        if (jumpPendingWhy.isEmpty() && c.invalid && !c.inFilter)
            jumpPendingWhy = QStringLiteral("This pair has failed, deal with the pair that caused it to fail first.");

        QString jumpWhy = jumpPendingWhy;
        if (jumpWhy.isEmpty() && c.inFilter)
            jumpWhy = QStringLiteral("Filtering is in progress, use the jump button to skip (Jump in the menu will move the file)");

        pairmenu::Entry jp;
        /*
         * The semantics of this entry in the filter is "Change these lines to jumped" (the other side of the deleted pair will be moved back),
         * It's not "just pick Pending" - the selected members are all InvalidA. According to the original name, people will think that there is nothing to jump to.
         */
        const QString jpText = (c.inFilter
                                    ? QStringLiteral("Skip these lines (recover deleted other side)")
                                    : QStringLiteral("Jump Pendings")) + scope;
        jp.text = withWhy(jpText, jumpPendingWhy);
        jp.enabled = jumpPendingWhy.isEmpty();
        {
            const QVector<std::shared_ptr<PairInfo>> tPtrs = c.pairTargets;
            jp.trigger = [this, tPtrs]() {
                const QVector<int> rows = indicesOfPairPointers(tPtrs);
                if (rows.size() != tPtrs.size()) {
                    createFloatingLabel(this,
                        QStringLiteral("The list has changed (only the %2 pair remains in the %1 pair), and the operation has been cancelled.")
                            .arg(tPtrs.size()).arg(rows.size()));
                    return;
                }
                jumpPendingPairs(rows);
            };
        }
        s.push_back(jp);

        pairmenu::Entry j2;
        j2.text = withWhy(QStringLiteral("Jump These Two Files (A + B)"), jumpWhy);
        j2.enabled = jumpWhy.isEmpty();
        {
            const std::shared_ptr<PairInfo> pPtr = c.pair;
            j2.trigger = [this, pPtr]() {
                const int row = indexOfPairPointer(pPtr);
                if (row < 0) {
                    createFloatingLabel(this, QStringLiteral("This pair is no longer in the list, Jump has been cancelled."));
                    return;
                }
                jumpForPair(row, JumpScope::TwoFiles);
            };
        }
        s.push_back(j2);

        pairmenu::Entry jd;
        jd.text = withWhy(QStringLiteral("Jump These Folders"), jumpWhy);
        jd.enabled = jumpWhy.isEmpty();
        {
            const std::shared_ptr<PairInfo> pPtr = c.pair;
            jd.trigger = [this, pPtr]() {
                const int row = indexOfPairPointer(pPtr);
                if (row < 0) {
                    createFloatingLabel(this, QStringLiteral("This pair is no longer in the list, Jump has been cancelled."));
                    return;
                }
                jumpForPair(row, JumpScope::Folders);
            };
        }
        s.push_back(jd);
        sections.push_back(s);
    }

    /* ---- 5) Status ---- */
    {
        pairmenu::Section s;
        addPairAction(s, QStringLiteral("Revert to Pending"), PairBatchAction::SetPending, restoreWhy);
        sections.push_back(s);
    }

    /* ---- 6) Open the directory ---- */
    {
        pairmenu::Section s;
        pairmenu::Entry ea;
        ea.text = QStringLiteral("Open A in Explorer");
        ea.enabled = !c.pathA.isEmpty();
        {
            const QString p = c.pathA;
            ea.trigger = [p]() { dedupenv::revealFileInExplorer(p); };
        }
        s.push_back(ea);

        pairmenu::Entry eb;
        eb.text = QStringLiteral("Open B in Explorer");
        eb.enabled = !c.pathB.isEmpty();
        {
            const QString p = c.pathB;
            eb.trigger = [p]() { dedupenv::revealFileInExplorer(p); };
        }
        s.push_back(eb);
        sections.push_back(s);
    }

    pairmenu::exec(anchor ? anchor : this, globalPos, sections);
}
void ImageDeduplicateWindow::applyActionToCurrentPair(ActionRecord::Type type)
{
    /*
     * Unified implementation of single-key operation (remove A / remove B / remove both / jump).
     *
     * Flow: action -> refresh only changed rows -> find the next Pending -> cut
     * to it. Each step is timed; when the total exceeds 150ms, one [Slow
     * operation] line is logged. In a 35,000-photo session this directly shows
     * whether the action, list refresh, finding the next pair or cutting
     * pictures is slow.
     */
    QElapsedTimer tm;
    tm.start();

    /*
     * The button is locked = the new picture has not yet appeared on the screen (see displayPairByIndex / onDisplayImagePainted).
     * The button itself has been disabled, but a/s/d/space these shortcut keys do not pass through the button -
     * If we don't stop here, "the keyboard can be deleted, but the buttons cannot be deleted", the protection will be in vain.
     */
    if (m_pairActionButtonsLocked) {
        createFloatingLabel(this, QStringLiteral("The picture is not on the screen yet, please wait until the pair is displayed before proceeding."));
        logDetail(QString("[%1] Ignore %2: The display picture has not yet been displayed on the screen, and the screen content is inconsistent with the current pair")
                    .arg(nowStr(), actionName(type)));
        return;
    }

    std::shared_lock<std::shared_mutex> lk(m_mutex);
    /*
     * Register "This thread already holds m_mutex": displayPairByIndex() will run internally later
     * IWD_WITH_MMUTEX_SHARED(). If you don’t register it, it will get the shared lock again——
     * If there happens to be a thread waiting for an exclusive lock at this moment (background reordering), the second sharing application will be blocked behind the writer.
     * And the writer is waiting for us to release - a direct deadlock.
     */
    MMutexScope mScope(g_iwdMMutexDepth);
    std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
    if (m_currentIndex < 0 || m_currentIndex >= (int)m_pairs.size())
        return;

    /*
     * This pair is still waiting for the last operation to be placed: pressing it again will act on the same file.
     * The disk status has not yet been determined - ignore it for now.
     * The time on the same disk rename is in milliseconds and cannot be felt normally; when a sharing conflict occurs and a retry occurs, it only takes a few hundred milliseconds.
     */
    if (m_awaitFileOpPair) {
        if (m_pairFileOpsInFlight.value(m_awaitFileOpPair.get(), 0) <= 0) {
            // Self-healing: The mark is still there but there is no operation in progress (thread pool exception/window is closing)
            m_awaitFileOpPair.reset();
        } else if (m_pairs[m_currentIndex] == m_awaitFileOpPair) {
            createFloatingLabel(this, QStringLiteral("This pair is still waiting for the results of the disk operation. Please wait a moment."));
            logDetail(QString("[%1] Ignore %2: The last operation is still waiting for the disk to be placed.")
                        .arg(nowStr(), actionName(type)));
            return;
        }
    }

    /*
     * It is not allowed to change the status when the directory direction has not been determined (FolderCompareWidget is on).
     *
     * During this period, it is unclear who is on the left and who owns A/B, which is a complete duplicate. The file deleted now is probably
     * The one the user wants when selecting "Keep B" in the next step; and the pair building/positioning/movement has not yet been completed.
     * Moving files on both sides at the same time will mess up the status.
     */
    if (blockedByFolderDecision(actionName(type)))
        return;

    /*
     * Filter status: The action semantics are completely different (only delete "the other side", remove A becomes finished),
     * Leave it to filterApplyAction to handle it alone without following the ordinary process.
     */
    if (m_filter.active) {
        filterApplyAction(type);
        return;
    }

    /*
     * Invalid rows are viewable now; do not let a/s/d/space apply destructive actions
     * to them through the generic path (use the row context menu: Remove/Restore/Jump).
     */
    if (m_currentIndex >= 0 && m_currentIndex < (int)m_pairs.size()) {
        bool invalid = false;
        {
            std::lock_guard<std::mutex> lkState(m_pairs[m_currentIndex]->stateMutex);
            invalid = pairLooksInvalid(m_pairs[m_currentIndex]->state, m_pairs[m_currentIndex]->invalidMask);
        }
        if (invalid) {
            createFloatingLabel(this, QStringLiteral("This pair is invalid; use its right-click menu (Restore / Jump / Remove)"));
            return;
        }
    }

    const int actedIndex = m_currentIndex;
    QVector<int> changed;
    changed.push_back(actedIndex);   // The line being operated must also be refreshed (applyActionToPair does not fill it in)

    // Put it forward: After the action, you should click it to check "whether this pair has any file operations in progress" and decide whether to move forward or hang up.
    shared_ptr<PairInfo> currentPair = m_pairs[m_currentIndex];
    {
        // Modifying the status of pair must be in stateMutex; m_showingA determines "which picture to display" and does not affect this
        std::lock_guard<std::mutex> lkState(currentPair->stateMutex);
        applyActionToPair(currentPair, type, &changed);
    }
    /*
     * Single pair processing beep (short pop).
     *
     * What the user wants is "you can know it takes effect even if you close your eyes": single pair -> pop, multi-select batch -> bubble pop,
     * The two sounds are obviously different. You don't need to go back and look at the list to know whether one pair or one piece moved just now.
     * Place it after "Status has been changed" - operations blocked by button lock/undetermined directory direction/filter will not sound.
     */
    dedupenv::playSound(DedupSound::SingleAction);
    const qint64 tApply = tm.elapsed();

    finalizePairStateChangeRows(changed, DuplicatePairListView::ScrollNever);
    const qint64 tList = tm.elapsed();

    /*
     * ===== If the backend rename is generated, don’t leave yet =====
     *
     * This step really puts the file operation into the queue (remove on one side / jump on one side),
     * It indicates that the disk has not yet been determined. Wait for it to come back before moving forward: Success -> Next Pending;
     * Failure -> The status is rolled back, the person stays in place, and handleFileOpResult plays an error sound and prompts to retry/skip.
     *
     * There is no file operation step (this side has already been accepted directly in duplicate and moveToDuplicate)
     * Not affected, just move forward immediately.
     */
    if (holdAdvanceUntilFileOpsSettle(currentPair)) {
        logDetail(QString("[%1] User %2 (button), pair %3: The disk operation has been submitted, wait until the disk is placed before moving forward")
                    .arg(nowStr(), actionName(type)).arg(actedIndex));
        const qint64 total2 = tm.elapsed();
        if (total2 > 150) {
            logDetail(QStringLiteral("[Slow operation] %1 pair=%2 Total %3ms | Apply %4 list refresh %5 (waiting for disk)")
                        .arg(actionName(type)).arg(actedIndex).arg(total2)
                        .arg(tApply).arg(tList - tApply), true);
        }
        return;
    }

    const int nextIndex = findNextPending();
    const qint64 tFind = tm.elapsed();

    if (nextIndex >= 0 && nextIndex < (int)m_pairs.size())
        displayPairByIndex(nextIndex, m_dataEpoch);
    else
        showNoMorePairs();
    const qint64 tDisplay = tm.elapsed() - tFind;

    logDetail(QString("[%1] User %2 (button), pair %3 -> %4")
                .arg(nowStr(), actionName(type)).arg(actedIndex).arg(nextIndex));

    const qint64 total = tm.elapsed();
    if (total > 150) {
        logDetail(QStringLiteral("[Slow operation] %1 pair=%2 Total %3ms | Apply %4 List refresh %5 Find next %6 Cut picture %7")
                    .arg(actionName(type)).arg(actedIndex).arg(total)
                    .arg(tApply).arg(tList - tApply).arg(tFind - tList)
                    .arg(tDisplay), true);
    }
}

void ImageDeduplicateWindow::dispatchPairAction(ActionRecord::Type type)
{
    /*
     * General entrance of button/shortcut key (a/s/d/ space): first look at the list and select a few pairs.
     *
     * In the past, these two entries only recognized m_currentIndex - the user selected a piece in the list,
     * Press remove A. Only the pair on the screen is processed, and the selection is equal to white selection; you can only right-click the menu to batch.
     * Now:
     * · Select > 1 pair -> batch process the entire selection (same implementation as the right-click batch menu),
     * Play "batch" sound effects (bubble pop);
     * · Select the 0/1 pair -> the original single pair path (only the currently displayed pair is processed),
     * Play "single pair" sound effect (pop).
     */
    if (m_pairActionButtonsLocked) {
        // The new picture is not on the screen yet: it is the same protection as the single-pair path, and the prompt is given by it (see applyActionToCurrentPair)
        applyActionToCurrentPair(type);
        return;
    }

    const QVector<int> selected = m_pairList ? m_pairList->selectedPairIndices()
                                            : QVector<int>();
    if (selected.size() > 1) {
        /*
         * The filter state has its own batch semantics (only touches the "other side"), go filterBatchAction;
         * Don't call applyBatchAction in the filter - it will reject it and ask you to exit the filter.
         */
        if (m_filter.active)
            filterBatchAction(selected, type);
        else
            applyBatchAction(selected, type);
        return;
    }

    applyActionToCurrentPair(type);
}

void ImageDeduplicateWindow::goToNextPair()
{
    /*
     * next: maintains the current pair of existing operations (Pending can also be regarded as "doing nothing"),
     * The cursor moves to the next **Pending** pair.
     *
     * Only recognize Pending: as "the next pair that is not Invalid",
     * So the rows that have been remove, dropped by jump, and finished in the filter will all be stopped -
     * The user presses next to find work, not to review the processed rows.
     * (If you want to review, click on the list, or press previous to go back.)
     *
     * Why it is needed: When the user jumps back to a very early pair and does not want to change anything after reading it,
     * In the past, you could only click the original action (remove A / remove B / …) again to move forward.
     * That would be tantamount to taking another action on a file that has already been processed - dangerous and counter-intuitive.
     */
    std::shared_lock<std::shared_mutex> lk(m_mutex);
    MMutexScope mScope(g_iwdMMutexDepth);
    std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
    if (m_pairs.empty())
        return;

    /*
     * Filtering mode: next only walks in the filtered set, and only stops at the members that "can still be processed"
     * (The deleted lines on the other side have no meaning).
     */
    if (m_filter.active) {
        const int pos = filterMemberPos(m_currentIndex);
        const int next = nextActionableMember(pos, +1);
        if (next < 0) {
            createFloatingLabel(this, QStringLiteral("There is no next processable item in the filter."));
            return;
        }
        displayPairByIndex(m_filter.members[next].pairIndex, m_dataEpoch);
        updateFilterUi();
        return;
    }

    // m_currentIndex may be equal to m_pairs.size() (all pairs are processed), and there is no way to go from there
    int i = (m_currentIndex < 0) ? 0 : m_currentIndex + 1;
    for (; i < (int)m_pairs.size(); ++i) {
        if (!m_pairs[i]) continue;
        std::lock_guard<std::mutex> lkState(m_pairs[i]->stateMutex);
        /*
         * Pairs that only stop at Pending: and are already RemovedA/B/Both, Skipped, and Invalid are not considered "next".
         * (The previous judgment was "not Invalid", so the processed pair will be stopped over and over again.)
         */
        if (m_pairs[i]->state == PairState::Pending)
            break;
    }

    if (i >= (int)m_pairs.size()) {
        logDetail(QString("[%1] next: There is no pending (pending) later, right").arg(nowStr()));
        createFloatingLabel(this, QStringLiteral("There are no pending pairs later"));
        return;
    }
    displayPairByIndex(i, m_dataEpoch);
    logDetail(QString("[%1] next -> pair %2(pending)").arg(nowStr()).arg(i));
}

void ImageDeduplicateWindow::goToNextFolderRegionPair()
{
    /*
     * next variant of directory deduplication mode: pair is sorted with "directory comparison area" priority
     * (The first level of sorting is clustered according to pairDirSortKey). Ordinary next only moves one pair back.
     * If there are still a series of pairs of the same directory in the same area, you have to press many times to get to the next directory.
     *
     * The landing point rule (the **first rule of the next area Pending**) is in folderregionjump.h,
     * There is a pure function and a single test; here it is only responsible for feeding m_pairs into (area key, status, invalid bit).
     * The region determination must use the same key function as the sorting function pairDirSortKey - how to cluster the sorting,
     * Here is how to identify the area, otherwise it will jump to other areas that are "still connected in the list".
     */
    if (!isFolderCompareMode()) {
        createFloatingLabel(this, QStringLiteral("Only the directory deduplication (folder comparison) mode has a directory comparison area."));
        return;
    }

    std::shared_lock<std::shared_mutex> lk(m_mutex);
    MMutexScope mScope(g_iwdMMutexDepth);
    std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
    if (m_pairs.empty())
        return;

    if (m_filter.active) {
        createFloatingLabel(this, QStringLiteral("The screening is in progress, please click finished to exit"));
        return;
    }

    /* Read one row on demand (jump once and read at most the few rows before the target), without pre-calculating the entire table region key */
    auto rowAt = [this](int i) -> folderregion::Row {
        folderregion::Row r;
        if (i < 0 || i >= (int)m_pairs.size() || !m_pairs[i])
            return r;                       // Blank line: region Leave blank
        const std::shared_ptr<PairInfo> &p = m_pairs[i];
        int ia = -1, ib = -1;
        {
            std::lock_guard<std::mutex> lkState(p->stateMutex);
            ia = p->idxA;
            ib = p->idxB;
            r.state       = p->state;
            r.invalidMask = p->invalidMask;
        }
        r.region = pairDirSortKey(ia, ib);
        return r;
    };

    const int i = folderregion::nextPendingRow((int)m_pairs.size(), rowAt, m_currentIndex);

    if (i < 0) {
        logLine(QStringLiteral("[%1] No next folder area").arg(nowStr()));
        createFloatingLabel(this, QStringLiteral("There is no other directory comparison area at the back."));
        return;
    }
    displayPairByIndex(i, m_dataEpoch);
    logDetail(QString("[%1] next-folder -> pair %2 (next directory comparison area)").arg(nowStr()).arg(i));
}

void ImageDeduplicateWindow::goToLastFolderRegionPair()
{
    /*
     * The reverse version of goToNextFolderRegionPair, the landing point rule is folderregionjump.h:
     * next: The **first item in the next area Pending**;
     * last: The lowest valid pair in the previous area (Pending is not required).
     *
     * Why is it "bottom" instead of the beginning of the area: when passing from back to front, what the user wants to see is this area
     * The last few pairs (usually the latest ones swept in), rather than going back to the beginning of the area.
     *
     * When there is no valid pair in that area (all deleted/all invalid), return to the bottom row——
     * It is better to stop on an invalid pair than to "press the key and stand still": the user will think that the shortcut key is not connected.
     */
    if (!isFolderCompareMode()) {
        createFloatingLabel(this, QStringLiteral("Only the directory deduplication (folder comparison) mode has a directory comparison area."));
        return;
    }

    std::shared_lock<std::shared_mutex> lk(m_mutex);
    MMutexScope mScope(g_iwdMMutexDepth);
    std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
    if (m_pairs.empty())
        return;

    if (m_filter.active) {
        createFloatingLabel(this, QStringLiteral("The screening is in progress, please click finished to exit"));
        return;
    }

    /* The range key must use the same function as the sorting function, otherwise it will jump to other areas that are "still connected in the list" */
    auto rowAt = [this](int i) -> folderregion::Row {
        folderregion::Row r;
        if (i < 0 || i >= (int)m_pairs.size() || !m_pairs[i])
            return r;
        const std::shared_ptr<PairInfo> &p = m_pairs[i];
        int ia = -1, ib = -1;
        {
            std::lock_guard<std::mutex> lkState(p->stateMutex);
            ia = p->idxA;
            ib = p->idxB;
            r.state       = p->state;
            r.invalidMask = p->invalidMask;
        }
        r.region = pairDirSortKey(ia, ib);
        return r;
    };

    const int target = folderregion::lastValidRowOfPreviousRegion((int)m_pairs.size(),
                                                                 rowAt, m_currentIndex);
    if (target < 0) {
        logDetail(QString("[%1] last-folder: There is no other directory comparison area in front of it").arg(nowStr()));
        createFloatingLabel(this, QStringLiteral("There is no other directory comparison area in front."));
        return;
    }

    const folderregion::Row landed = rowAt(target);
    displayPairByIndex(target, m_dataEpoch);
    logDetail(QString("[%1] last-folder -> pair %2 (the last %3 in the previous area)")
                .arg(nowStr()).arg(target)
                .arg(pairLooksInvalid(landed.state, landed.invalidMask)
                         ? QStringLiteral("pair (no valid pair in this area)")
                         : QStringLiteral("valid pair")));
}

void ImageDeduplicateWindow::goToPreviousPair()
{
    std::shared_lock<std::shared_mutex> lk(m_mutex);
    MMutexScope mScope(g_iwdMMutexDepth);
    std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
    if (m_pairs.empty())
        return;

    if (m_filter.active) {
        int pos = filterMemberPos(m_currentIndex);
        if (pos < 0) pos = (int)m_filter.members.size();
        const int prev = nextActionableMember(pos, -1);
        if (prev < 0) {
            createFloatingLabel(this, QStringLiteral("There is no previous processable item in the filter."));
            return;
        }
        displayPairByIndex(m_filter.members[prev].pairIndex, m_dataEpoch);
        updateFilterUi();
        return;
    }

    if (m_currentIndex == 0) {
        logDetail(QString("[%1] No previous pair available").arg(nowStr()));
        return;
    }
    if (m_currentIndex < 0) {
        logDetail(QString("[%1] No previous pair available").arg(nowStr()));
        return;
    }

    // Cross-border (when all pair are processed, m_currentIndex == m_pairs.size()) must also be able to return to the last group
    int i = qMin(m_currentIndex, (int)m_pairs.size()) - 1;
    for (; i >= 0; --i) {
        std::lock_guard<std::mutex> lkState(m_pairs[i]->stateMutex);
        if (!pairLooksInvalid(m_pairs[i]->state, m_pairs[i]->invalidMask))
            break;
    }

    if (i < 0) {
        logDetail(QString("[%1] No valid previous pair found").arg(nowStr()));
        return;
    }
    displayPairByIndex(i, m_dataEpoch);
    logDetail(QString("[%1] Previous: returned to pair %2").arg(nowStr()).arg(i));
}

void ImageDeduplicateWindow::on_btn_rm_a_clicked()
{
    /*
     * In the filtering state, this button has been changed to "finished" (see updateFilterUi):
     * Click it to exit filtering. Note that the exit time is completely decided by the user, and will not be determined by the user.
     * "All filter items have been processed" automatically ends - the user may have to go back and change their mind.
     */
    if (m_filter.active) {
        finishSimilarityFilter();
        return;
    }
    dispatchPairAction(ActionRecord::RemoveA);
}

void ImageDeduplicateWindow::on_btn_rm_b_clicked()
{
    dispatchPairAction(ActionRecord::RemoveB);
}

void ImageDeduplicateWindow::on_btn_rm_both_clicked()
{
    dispatchPairAction(ActionRecord::RemoveBoth);
}

void ImageDeduplicateWindow::on_btn_jmp_clicked()
{
    dispatchPairAction(ActionRecord::Skip);
}


void ImageDeduplicateWindow::on_btn_auto_rm_clicked()
{
    if (blockedByFolderDecision(QStringLiteral("auto remove")))
        return;
    if (m_filter.active) {
        createFloatingLabel(this, QStringLiteral("Cannot be used in filtering state auto remove"));
        logDetail(QStringLiteral("[%1] Ignore auto remove in filtering state").arg(nowStr()));
        return;
    }

    std::unique_lock<std::shared_mutex> lk(m_mutex);
    /*
     * "This thread already holds m_mutex" must be registered.
     * This function holds an exclusive lock throughout the process, and will later call displayPairByIndex()/finalizePairStateChange()
     * The internal functions will add shared locks on demand; if they are not registered, they will think that the lock is not held.
     * Get the shared lock under the exclusive lock - recursive locking in the same thread, direct deadlock on Windows SRWLock.
     */
    MMutexScope mScope(g_iwdMMutexDepth);

    std::vector<int> candidates;
    for (int i = 0; i < (int)m_pairs.size(); ++i) {
        std::shared_ptr<PairInfo> p = m_pairs[i];
        if (!p) continue;

        {
            std::lock_guard<std::mutex> lkState(p->stateMutex);
            if (p->state != PairState::Pending) continue;
            if (!p->pixelRatioComputed) continue;
            if (p->pixelDiffRatio > m_pixdiffThreshold) continue;
        }

        candidates.push_back(i);
    }

    int autoCount = 0;
    bool ignoreSizeOption = ui.cb_IgnoreSize->isChecked(); // <-- New: switch to ignore file size comparisons
    /*
     * Those batches with identical pixels went to separate verdicts (see pixelIdentical branch below),
     * Only by keeping separate accounts can you see at a glance in the log "which rule was used to delete this time."
     */
    int pixKeepSmaller = 0;    // Keep small, delete large
    int pixFixedRemoveB = 0;   // Ignore Size Fixed deletion after checking B
    int pixEqualKeptA = 0;     // Even the size is the same -> keep A and delete B

    for (int idx : candidates) {
        if (idx < 0 || idx >= (int)m_pairs.size()) continue;
        shared_ptr<PairInfo> p= m_pairs[idx];
        if (!p) continue;

        /*
         * Subscript out-of-bounds check: The life cycle of the FileEntry array and pair is managed by epoch.
         * But a idx of stale is enough to make Debug STL directly abort at the subscript access point.
         * It is better to skip this pair and keep a log here than to change the status with illegal subscripts.
         */
        if (p->idxA < 0 || p->idxA >= (int)m_files.size()
            || p->idxB < 0 || p->idxB >= (int)m_files.size()) {
            logDetail(QString("[%1] skipping pair: File subscript out of bounds idxA=%2 idxB=%3 files=%4")
                        .arg(nowStr()).arg(p->idxA).arg(p->idxB).arg(m_files.size()), true, 1);
            continue;
        }

        {
            std::lock_guard<std::mutex> lkState(p->stateMutex);
            if (p->state != PairState::Pending) {
                continue;
            }
        }
        std::lock_guard<std::mutex> lkState(p->stateMutex);
        FileEntry&A = m_files[p->idxA], &B = m_files[p->idxB];

        QFileInfo fiA(A.currentPath), fiB(B.currentPath);
        /*
         * Files that are being moved in transit cannot be processed as "does not exist on disk":
         * Its path is being pushed by the queue (for example, duplicate has just been moved into the queue, and the disk has not been moved yet),
         * Judging by disk status will mistakenly skip this pair.
         */
        const bool missingA = !hasPendingFileOp(p->idxA) && !fiA.exists();
        const bool missingB = !hasPendingFileOp(p->idxB) && !fiB.exists();
        if (missingA || missingB) {
            logDetail(QString("[%1] skipping pair %2/%3 because one file no longer exists")
                        .arg(nowStr()).arg(A.currentPath).arg(B.currentPath), true, 1);
            continue;
        }
        if (A.inDuplicate || B.inDuplicate) {
            logDetail(QString("[%1] skipping pair %2/%3 because one side already in duplicate")
                        .arg(nowStr()).arg(A.currentPath).arg(B.currentPath), true, 1);
            continue;
        }

        int rA = qualityRank(A);
        int rB = qualityRank(B);

        // --- Decision: Focus on folderPriority, tend to delete pictures from folder that is further back ---
        ActionRecord::Type toDo = ActionRecord::None;
        const FileEntry *keep = nullptr;
        const FileEntry *remove = nullptr;
        bool removeIsA = false;

        /*
         * The pixels are exactly the same (pix diff == 0), which is an independent set of decisions, and the priority is
         *
         * File Size > Collection Direction/Directory Order
         *
         * Why: Every pixel decoded is the same, which means there is no difference in the content on both sides. At this time the file
         * It is more likely that it contains redundant information (embedded thumbnails, EXIF/ICC, redundant blocks) or has been re-
         * Encoded - leaving the big one is just taking up space, and deleting the big one is the only option without losing anything.
         * So as long as the file size determines the winner, keep the smaller one; even the size is the same (both sides are really exactly the same)
         * Then returned "Keep A and delete B".
         *
         * If Ignore Size is checked, the opposite is true: Fixed deletion of the right side B - the meaning of this switch in this branch
         * It's "Don't compare with me, delete all B", and it doesn't even care about the direction of the collection (if there is a real conflict, a log will be written).
         *
         * Here, the pixels of qualityRank: are also the same, and the format gear has no meaning.
         * (A typical example is that the lossless re-encoding PNG is larger than the original JPEG).
         */
        const bool pixelIdentical = p->pixelRatioComputed && p->pixelDiffRatio <= 0.0;
        const QString folderKeep = folderKeepDirFor(p->idxA, p->idxB);

        enum class PixIdenticalMode { None, KeepSmaller, FixedB, EqualKeepA };
        PixIdenticalMode pixMode = PixIdenticalMode::None;

        if (pixelIdentical) {
            keep = &A; remove = &B; removeIsA = false; toDo = ActionRecord::RemoveB;
            if (ignoreSizeOption) {
                pixMode = PixIdenticalMode::FixedB;
                if (!folderKeep.isEmpty() && dedup::isUnderOrEqual(B.currentPath, folderKeep)) {
                    logDetail(QString("[%1] The pixels are exactly the same: Ignore Size is fixed to delete B, and B is under %2 on the collection side - press the switch to delete as intended")
                                .arg(nowStr()).arg(folderKeep), true);
                }
            } else if (A.filesize != B.filesize) {
                // Keep the small ones: the larger ones are the result of redundancy/recoding
                pixMode = PixIdenticalMode::KeepSmaller;
                if (A.filesize > B.filesize) {
                    keep = &B; remove = &A; removeIsA = true; toDo = ActionRecord::RemoveA;
                }
            } else {
                pixMode = PixIdenticalMode::EqualKeepA;   // Really identical: keep A and delete B
            }
        } else {
            /*
             * Collection priority: When the two top-level subdirectories of the same input directory (half-checked) have been oriented,
             * The collection side must be preserved - otherwise auto remove will break up the collection, which is contrary to the original intention of directory determination.
             */
            if (!folderKeep.isEmpty()) {
                if (dedup::isUnderOrEqual(A.currentPath, folderKeep)) {
                    keep = &A; remove = &B; removeIsA = false; toDo = ActionRecord::RemoveB;
                } else if (dedup::isUnderOrEqual(B.currentPath, folderKeep)) {
                    keep = &B; remove = &A; removeIsA = true; toDo = ActionRecord::RemoveA;
                }
            }

            if (toDo == ActionRecord::None && A.folderPriority != B.folderPriority) {
                if (A.folderPriority < B.folderPriority) {
                    keep = &A; remove = &B; removeIsA = false; toDo = ActionRecord::RemoveB;
                } else {
                    keep = &B; remove = &A; removeIsA = true; toDo = ActionRecord::RemoveA;
                }
            } else if (toDo == ActionRecord::None) {
                if (rA > rB) { keep = &A; remove = &B; removeIsA = false; toDo = ActionRecord::RemoveB; }
                else if (rB > rA) { keep = &B; remove = &A; removeIsA = true; toDo = ActionRecord::RemoveA; }
                else {
                    long areaA = (long)A.size.width() * A.size.height();
                    long areaB = (long)B.size.width() * B.size.height();
                    if (areaA > areaB) { keep = &A; remove = &B; removeIsA = false; toDo = ActionRecord::RemoveB; }
                    else if (areaB > areaA) { keep = &B; remove = &A; removeIsA = true; toDo = ActionRecord::RemoveA; }
                    else {
                        if (A.filesize >= B.filesize) { keep = &A; remove = &B; removeIsA = false; toDo = ActionRecord::RemoveB; }
                        else { keep = &B; remove = &A; removeIsA = true; toDo = ActionRecord::RemoveA; }
                    }
                }
            }
        }

        bool shouldSkip = false;
        if (pixelIdentical) {
            /*
             * A pair with the same pixels is no guarantee of quality:
             * The area must be the same (consistent at the pixel level);
             * The format gear is meaningless (same as above);
             * And "the big ones to be deleted are bigger than the big ones to keep" is exactly the stated intention of this branch (keep the small ones and delete the big ones),
             * If the following filesize protection rule is blocked, it means that this rule has never taken effect.
             */
        } else {
            long removeArea = (long)remove->size.width() * remove->size.height();
            long keepArea = (long)keep->size.width() * keep->size.height();

            // If the user does not check Ignore file size, the original "skip if file size is larger" logic is retained.
            if (!ignoreSizeOption && remove->filesize > keep->filesize) {
                logDetail(QString("[%1] skipping auto-remove pair (%2 vs %3): remove candidate larger filesize (%4 > %5)")
                            .arg(nowStr()).arg(A.currentPath).arg(B.currentPath)
                            .arg(remove->filesize).arg(keep->filesize), true);
                shouldSkip = true;
            } else if (removeArea > keepArea) {
                logDetail(QString("[%1] skipping auto-remove pair (%2 vs %3): remove candidate larger pixel dimensions (%4x%5 > %6x%7)")
                            .arg(nowStr()).arg(A.currentPath).arg(B.currentPath)
                            .arg(remove->size.width()).arg(remove->size.height())
                            .arg(keep->size.width()).arg(keep->size.height()), true);
                shouldSkip = true;
            } else if (qualityRank(*remove) > qualityRank(*keep)) {
                logDetail(QString("[%1] skipping auto-remove pair (%2 vs %3): remove candidate has higher format rank (%4 > %5)")
                            .arg(nowStr()).arg(A.currentPath).arg(B.currentPath)
                            .arg(qualityRank(*remove)).arg(qualityRank(*keep)), true);
                shouldSkip = true;
            }
        }

        if (shouldSkip) continue;

        applyActionToPair(p, toDo);
        autoCount++;

        if (pixMode == PixIdenticalMode::KeepSmaller) ++pixKeepSmaller;
        else if (pixMode == PixIdenticalMode::FixedB) ++pixFixedRemoveB;
        else if (pixMode == PixIdenticalMode::EqualKeepA) ++pixEqualKeptA;

        // Note: The removed concise log is output by applyActionToPair (format: rm A/B at <path>)
    }

    /*
     * The prompt tone of auto remove is divided into three types according to "how many pairs are actually removed" (user requirements):
     * Multiple pairs -> Batch tone (bubble pop)
     * One pair -> Single pair (pop)
     * Neither pair has been removed -> Mahjong sound (sfxmint mahjong), clearly telling the user that "the button rang but nothing happened",
     * Otherwise, users facing a screen of Pending will think that the buttons are unresponsive.
     * Pay attention to using autoCount instead of candidates.size(): there may be candidates that are "deleted more than retained".
     * Protection rules skipped.
     */
    if (autoCount > 1)
        dedupenv::playSound(DedupSound::BatchAction);
    else if (autoCount == 1)
        dedupenv::playSound(DedupSound::SingleAction);
    else
        dedupenv::playSound(DedupSound::NothingRemoved);

    std::lock_guard<std::mutex> lkIndex(currentIndexMutex);

    logLine(QStringLiteral("[%1] Auto-removed %2 pair(s)").arg(nowStr()).arg(autoCount), true);

    if (pixKeepSmaller > 0 || pixFixedRemoveB > 0 || pixEqualKeptA > 0) {
        logDetail(QString("[%1] The pixels are exactly the same: %2 is small and large, %3 is small and large, Ignore Size is fixed and deleted, B,"
                        "%4 Leave A for exactly the same size and delete B")
                    .arg(nowStr()).arg(pixKeepSmaller).arg(pixFixedRemoveB).arg(pixEqualKeptA));
    }

    /*
     * Change the status in batches (including Invalid) and refresh the whole.
     * The scrolling position of ScrollNever: is not determined here. It is left to the following to make a unified decision whether to move forward.
     */
    finalizePairStateChange(DuplicatePairListView::ScrollNever);

    /*
     * After automatic deduplication, if the currently displayed pair is no longer Pending (it has been deduplicated, or its A/B has been
     * Otherwise, if pair is removed and Invalid is removed, it will jump to the next Pending - instead of replacing a pair already
     * The processed image continues to remain on the screen, allowing the user to manually click again before leaving.
     */
    advanceToNextPendingAfterBatch();
}


void ImageDeduplicateWindow::on_btn_clear_clicked()
{
    ui.pte_log->clear();
}

void ImageDeduplicateWindow::on_sb_pixdiff_valueChanged(double v)
{
    m_pixdiffThreshold = v;
}

void ImageDeduplicateWindow::on_sb_area_valueChanged(double v)
{
    m_areaThreshold = v;
}

///////////////////////////
// highlight timer
///////////////////////////
bool ImageDeduplicateWindow::eventFilter(QObject *obj, QEvent *event) {
    /*
     * App-level Tab interception in filter state: QWidget::event consumes Tab for
     * focus traversal before keyPressEvent, so Tab only reaches us for the list /
     * picture via their own event filters. Catch it here for every widget of this
     * window (buttons, splitters, ...) while a filter is active.
     */
    if (event->type() == QEvent::KeyPress && m_filter.active) {
        auto *ke = static_cast<QKeyEvent *>(event);
        const Qt::KeyboardModifiers mods = ke->modifiers() & ~Qt::KeypadModifier;
        if (mods == Qt::NoModifier && ke->key() == Qt::Key_Tab) {
            const QWidget *wdg = qobject_cast<QWidget *>(obj);
            const QWidget *modal = QApplication::activeModalWidget();
            const bool modalBlocks = modal && modal != this && !isAncestorOf(modal);
            const bool mine = (wdg && (wdg == this || isAncestorOf(wdg)))
                              || obj == windowHandle();
            if (mine && !modalBlocks) {
                finishSimilarityFilter();
                return true;
            }
        }
    }
    if((obj == ui.lb_path_a||obj== ui.lb_path_b)&& event->type() == QEvent::MouseButtonPress){
        /*
         * Left click: Locate in the resource manager.
         * Right click: Copy the full path - Unify the conflict window with clear file,
         * All "label showing paths" follow this rule.
         */
        auto *me = static_cast<QMouseEvent *>(event);
        auto *lb = qobject_cast<QLabel *>(obj);
        if (lb && me->button() == Qt::RightButton) {
            QApplication::clipboard()->setText(lb->text());
            return true;
        }
        dedupenv::revealFileInExplorer(qobject_cast<QLabel*>(obj)->text());
        return true;
    }
    /*
     * Filter-mode shortcut keys (a/s/d, space, Tab) must work no matter which
     * control has focus: the filter list consumes plain letters for its keyboard
     * search, the log consumes them for text editing, and Tab would otherwise be
     * turned into focus traversal. Forward plain filter keys to the window handler.
     */
    auto forwardFilterKey = [this](QKeyEvent *ke) -> bool {
        if (!ke || !m_filter.active) return false;
        const Qt::KeyboardModifiers mods = ke->modifiers() & ~Qt::KeypadModifier;
        if (mods != Qt::NoModifier) return false;
        switch (ke->key()) {
        case Qt::Key_Tab:
        case Qt::Key_D:
        case Qt::Key_A:
        case Qt::Key_S:
        case Qt::Key_Space:
            keyPressEvent(ke);
            return true;
        default:
            return false;
        }
    };
    /*
     * The read-only log box will treat ←/→ as a "moving cursor", so when the focus falls on the log
     * previous/next shortcut key is invalid. Here, these two keys are transferred to the window for processing, and the other keys remain as usual.
     * (Ctrl+A still leaves the log to itself: copying an entire log is the normal use of that control.)
     */
    if (obj == ui.pte_log && event->type() == QEvent::KeyPress) {
        auto *ke = static_cast<QKeyEvent *>(event);
        if (forwardFilterKey(ke))
            return true;
        if (ke->modifiers() == Qt::NoModifier
            && (ke->key() == Qt::Key_Left || ke->key() == Qt::Key_Right)) {
            if (ke->key() == Qt::Key_Left) goToPreviousPair();
            else                           goToNextPair();
            return true;
        }
    }
    /*
     * Navigation keys on list/big picture controls: **stop before the control itself**.
     *
     * Previously relied on the implicit path "control ignore -> event bubbles along the parent chain to the window", the behavior depends on
     * Has the control base class consumed this key first (QListView will consume ←/→). So as soon as the focus enters the list,
     * "Right-click to jump to the next pair" sometimes works sometimes. Explicit interception here, shared with window keyPressEvent
     * For the same judgment (handleNavigationShortcut), the semantics of the three places (window/list/big picture) are completely consistent.
     */
    if ((obj == m_pairList || obj == m_display) && event->type() == QEvent::KeyPress) {
        auto *ke = static_cast<QKeyEvent *>(event);
        if (forwardFilterKey(ke))
            return true;
        if (handleNavigationShortcut(ke))
            return true;
    }
    return QObject::eventFilter(obj, event);
}

QString pairStateToString(PairState state) {
    switch (state ) {
    case Pending:       return "Pending";
    case RemovedA:      return "RemovedA";
    case RemovedB:      return "RemovedB";
    case RemovedBoth:   return "RemovedBoth";
    case Skipped:       return "Skipped";
    case InvalidA:      return "InvalidA";
    case InvalidB:      return "InvalidB";
    case InvalidBoth:   return "InvalidBoth";
    default:            return "Unknown";
    }
}

/* ==================================================================
 * DuplicatePairListView interactive implementation
 * ================================================================== */

const char *pairStateName(PairState state)
{
    switch (state) {
    case PairState::Pending:      return "Pending";
    case PairState::RemovedA:     return "RemovedA";
    case PairState::RemovedB:     return "RemovedB";
    case PairState::RemovedBoth:  return "RemovedBoth";
    case PairState::Skipped:      return "Skipped";
    case PairState::InvalidA:     return "InvalidA";
    case PairState::InvalidB:     return "InvalidB";
    case PairState::InvalidBoth:  return "InvalidBoth";
    default:                      return "Unknown";
    }
}

void ImageDeduplicateWindow::onPairActivated(int pairIndex)
{
    // Programmatic selection (such as synchronizing a list after a jump) should not trigger a jump in turn.
    if (m_suppressListActivation) {
        return;
    }
    if (pairIndex < 0) {
        return;
    }

    /*
     * Invalid rows are viewable like any other row (no auto-jump): use the row's
     * context menu to jump to the pair that invalidated A/B, or to restore a side.
     */
    {
        std::shared_lock<std::shared_mutex> lk(m_mutex);
        if (pairIndex >= (int)m_pairs.size()) {
            return;
        }
    }

    // User manual selection: You can jump directly to this pair.
    // Pay attention to using ScrollNever - this line was just clicked by him and was already in the field of view.
    // Letting the list scroll again (especially if it is still centered, it will obviously "jump") is purely interference.
    std::shared_lock<std::shared_mutex> lk(m_mutex);
    std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
    if (pairIndex >= (int)m_pairs.size()) return;
    displayPairByIndex(pairIndex, m_dataEpoch, DuplicatePairListView::ScrollNever);
    logDetail(QString("[%1] List jump to pair %2").arg(nowStr()).arg(pairIndex));
}

void ImageDeduplicateWindow::onInvalidPairActivated(int pairIndex, bool preferA)
{
    Q_UNUSED(preferA);
    /*
     * Legacy signal entry: invalid rows are now viewed like normal rows and never
     * auto-jump. Keep it as "view this pair" in case anything still emits it.
     */
    onPairActivated(pairIndex);
}

void ImageDeduplicateWindow::onPairListLazyLoad(const QVector<int> &pairIndices)
{
    loadPairListThumbnails(pairIndices);
}

void ImageDeduplicateWindow::onPairListBatchAction(const QVector<int> &pairIndices, int actionType)
{
    ActionRecord::Type type = ActionRecord::None;
    switch (static_cast<PairBatchAction>(actionType)) {
    case PairBatchAction::SetRemovedA:    type = ActionRecord::RemoveA;    break;
    case PairBatchAction::SetRemovedB:    type = ActionRecord::RemoveB;    break;
    case PairBatchAction::SetRemovedBoth: type = ActionRecord::RemoveBoth; break;
    case PairBatchAction::SetSkipped:     type = ActionRecord::Skip;       break;
    case PairBatchAction::SetPending:     type = ActionRecord::None;       break;
    }

    /*
     * The filter status goes through a separate batch channel.
     *
     * Ordinary batches will span beyond the filter list, and the semantics of remove for applyActionToPair are
     * "When you change your mind, bring back the other side first" - in screening, that is equivalent to bringing back the other side that was just deleted.
     * Therefore, only the rows that "belong to the filtered collection" are filtered and the rest are skipped.
     */
    if (m_filter.active) {
        filterBatchAction(pairIndices, type);
        return;
    }

    applyBatchAction(pairIndices, type);
}

void ImageDeduplicateWindow::onPairListPairAction(int pairIndex, int actionType)
{
    /*
     * "Only affects this pair" action in the right-click menu.
     *
     * The difference between batch channel (applyBatchAction):
     * · Only one pair is moved, so row-level refresh can be performed without rebuilding the entire table;
     * · If what is moved happens to be the currently displayed pair, proceed directly to the next pair to be processed after processing.
     * Be consistent with the button's behavior (otherwise the user would have to press next themselves).
     */
    const PairBatchAction action = static_cast<PairBatchAction>(actionType);

    ActionRecord::Type type = ActionRecord::None;
    switch (action) {
    case PairBatchAction::SetRemovedA:    type = ActionRecord::RemoveA;    break;
    case PairBatchAction::SetRemovedB:    type = ActionRecord::RemoveB;    break;
    case PairBatchAction::SetRemovedBoth: type = ActionRecord::RemoveBoth; break;
    case PairBatchAction::SetSkipped:     type = ActionRecord::Skip;       break;
    case PairBatchAction::SetPending:     type = ActionRecord::None;       break;
    }

    QElapsedTimer tm;
    tm.start();

    /*
     * Screening: The action semantics are different and must be diverted before getting m_mutex ——
     * filterRemoveOtherSide will internally use refreshFilterList() (rebuild the entire table), so you need to get the lock yourself.
     * If you already hold m_mutex, you will be grabbing the lock by yourself.
     */
    if (m_filter.active) {
        filterPairAction(pairIndex, type);
        return;
    }

    std::shared_lock<std::shared_mutex> lk(m_mutex);
    std::lock_guard<std::mutex> lkIndex(currentIndexMutex);

    if (blockedByFolderDecision(QStringLiteral("Right click action")))
        return;
    if (pairIndex < 0 || pairIndex >= (int)m_pairs.size())
        return;

    shared_ptr<PairInfo> p = m_pairs[pairIndex];
    if (!p) return;

    /*
     * An invalid pair is not allowed to be "removed" (its files have been processed by other pairs);
     * It is also not allowed to restore to Pending here - that is equivalent to canceling the other pairs of remove.
     * The judgment uses pairLooksInvalid:Skipped/Removed* as long as invalidMask is non-0, it is also considered invalid.
     */
    bool invalid = false;
    int causeForMsg = -1;
    {
        std::lock_guard<std::mutex> lkState(p->stateMutex);
        invalid = pairLooksInvalid(p->state, p->invalidMask);
        causeForMsg = (p->invalidCauseForA > 0) ? p->invalidCauseForA - 1
                                               : p->invalidCauseForB - 1;
    }
    if (invalid) {
        /*
         * Failure does not mean "can't do anything".
         *
         * Failure only means that [one side] has been removed by another pair (for example, InvalidB:B is gone, but A is still there).
         * Then "remove A" is a completely independent decision and should be allowed - the result is a composite state
         * InvalidB + RemovedA (the status is still InvalidB, the superimposed bit mark A was deleted in this pair).
         * In turn InvalidA allows remove B. The side to be deleted was not there, so I refused.
         *
         * It cannot go applyActionToPair:. It regards RemoveA as a "change of mind" and will move the other side first.
         * Restoring from duplicate - On a failed pair this is equivalent to undoing the deletion of the offending pair.
         * removeSideOfPair is the correct semantics of "only delete this side".
         */
        if (type == ActionRecord::RemoveA || type == ActionRecord::RemoveB) {
            const bool sideA = (type == ActionRecord::RemoveA);
            int fileIdx = -1;
            {
                std::lock_guard<std::mutex> lkState(p->stateMutex);
                fileIdx = sideA ? p->idxA : p->idxB;
            }
            const bool alive = fileIdx >= 0 && fileIdx < (int)m_files.size()
                               && !m_files[fileIdx].inDuplicate
                               && !m_files[fileIdx].currentPath.isEmpty();
            if (!alive) {
                createFloatingLabel(this, sideA
                                              ? QStringLiteral("The A side has already entered duplicate and cannot be deleted.")
                                              : QStringLiteral("The B side has already entered duplicate and cannot be deleted."));
                return;
            }

            bool ok = false;
            QVector<int> changed;
            changed.push_back(pairIndex);
            {
                std::lock_guard<std::mutex> lkState(p->stateMutex);
                ok = removeSideOfPair(p, sideA, &changed);
            }
            if (ok) {
                finalizePairStateChangeRows(changed, DuplicatePairListView::ScrollNever);
                logDetail(QStringLiteral("[%1] Remove %2 from the failed pair -> pair %3 (composite state)")
                            .arg(nowStr(), sideA ? QStringLiteral("A") : QStringLiteral("B"))
                            .arg(pairIndex));
            } else {
                createFloatingLabel(this, QStringLiteral("Removal failed (see log)"));
            }
            return;
        }

        /* Restore to Pending and leave it to the following public path: restorePairToPending Only delete this pair of deleted pictures */
        if (type != ActionRecord::None) {
            const int cause = findInvalidCausePair(pairIndex, /*preferA=*/true);
            createFloatingLabel(this, cause >= 0
                                          ? QStringLiteral("This pair has expired, please go to pair %1 to modify it").arg(cause)
                                          : QStringLiteral("This pair has failed, deal with the pair that caused it to fail first."));
            logDetail(QStringLiteral("[%1] Right-click action rejected: pair %2 has expired (reason pair=%3)")
                        .arg(nowStr()).arg(pairIndex)
                        .arg(cause >= 0 ? QString::number(cause) : QStringLiteral("unknown")), true);
            return;
        }
    }

    QVector<int> changed;
    changed.push_back(pairIndex);

    if (type == ActionRecord::None) {
        // restorePairToPending Take stateMutex inside yourself, do not lock it outside first
        if (!restorePairToPending(p))
            return;
        // Restoration will return other Invalid rows "containing the same file" to Pending, which cannot be covered by row-level refresh.
        // But the quantity is very small - the entire table is still refreshed here to ensure that the Invalid/A-B mark must be synchronized
        finalizePairStateChange(DuplicatePairListView::ScrollNever);
    } else {
        {
            std::lock_guard<std::mutex> lkState(p->stateMutex);
            applyActionToPair(p, type, &changed);
        }
        finalizePairStateChangeRows(changed, DuplicatePairListView::ScrollNever);
    }

    logDetail(QStringLiteral("[%1] Right click %2 -> pair %3")
                .arg(nowStr(), actionName(type)).arg(pairIndex));
    // The right-click single pair action is also "one single pair processing": use the same pop as the button/shortcut key
    dedupenv::playSound(DedupSound::SingleAction);

    /*
     * The current pair is moved, and it is no longer Pending -> Go to the next pending pair.
     * "Restore to Pending" does not advance (the user just needs to stay here to change his or her mind).
     */
    if (pairIndex == m_currentIndex && type != ActionRecord::None) {
        bool stillPending = false;
        {
            std::lock_guard<std::mutex> lkState(p->stateMutex);
            stillPending = (p->state == PairState::Pending);
        }
        if (!stillPending) {
            const int nextIndex = findNextPending();
            if (nextIndex >= 0 && nextIndex < (int)m_pairs.size())
                displayPairByIndex(nextIndex, m_dataEpoch);
            else
                showNoMorePairs();
        }
    }

    const qint64 total = tm.elapsed();
    if (total > 150) {
        logDetail(QStringLiteral("[Slow operation] Right click %1 pair=%2 Total %3ms")
                    .arg(actionName(type)).arg(pairIndex).arg(total), true);
    }
}

/* ==========================================================================
 * Binary deduplication of resource files (non-images)
 * PSD/ZIP/GIF/MP4, etc.: binary identical -> subset side-shifted into duplicate; different -> not considered a duplicate.
 * html/txt/json/tscch is an auxiliary file and is ignored directly.
 * ========================================================================== */

static bool isAuxSuffix(const QString &s)
{
    return s == QLatin1String("html") || s == QLatin1String("htm")
        || s == QLatin1String("txt") || s == QLatin1String("json")
        || s == QLatin1String("tscch");
}

int ImageDeduplicateWindow::dedupeResourceFiles()
{
    if (m_folderKeep.isEmpty()) return 0;
    if (m_fileOpMode != FileOpMode::Immediate || m_importSessionActive) return 0;

    const QStringList imageExts = dedup::supportedExtensions();

    auto collect = [&](const QString &dir, QSet<QString> *out) {
        QDirIterator it(dir, QDir::Files | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString path = it.next();
            const QFileInfo fi(path);
            if (fi.absolutePath().endsWith(QStringLiteral("/duplicate"), Qt::CaseInsensitive)
                || fi.absolutePath().endsWith(QStringLiteral("\\duplicate"), Qt::CaseInsensitive))
                continue;   // Those already in duplicate will no longer participate
            const QString sfx = fi.suffix().toLower();
            if (isAuxSuffix(sfx)) continue;           // Auxiliary files ignored
            if (imageExts.contains(sfx)) continue;    // Send the picture to the picture channel
            out->insert(QDir::cleanPath(path));
        }
    };

    int moved = 0;
    for (auto it = m_folderKeep.constBegin(); it != m_folderKeep.constEnd(); ++it) {
        const QStringList parts = it.key().split(QLatin1Char('|'));
        if (parts.size() != 2) continue;

        const QString keepDir = it.value();
        const QString subDir = (parts[0] == keepDir) ? parts[1] : parts[0];
        if (keepDir.isEmpty() || subDir.isEmpty() || keepDir == subDir) continue;

        QSet<QString> keepFiles, subFiles;
        collect(keepDir, &keepFiles);
        collect(subDir, &subFiles);
        if (keepFiles.isEmpty() || subFiles.isEmpty()) continue;

        // Divide buckets by size and calculate hashes only for files of the same size
        QHash<qint64, QStringList> keepBySize;
        for (const QString &f : std::as_const(keepFiles))
            keepBySize[QFileInfo(f).size()] << f;

        for (const QString &sf : std::as_const(subFiles)) {
            const qint64 size = QFileInfo(sf).size();
            const auto bucket = keepBySize.constFind(size);
            if (bucket == keepBySize.constEnd()) continue;

            QFile sfFile(sf);
            if (!sfFile.open(QIODevice::ReadOnly)) continue;
            const QByteArray subHash = QCryptographicHash::hash(sfFile.readAll(),
                                                                QCryptographicHash::Sha256);
            sfFile.close();

            bool same = false;
            for (const QString &kf : bucket.value()) {
                QFile kfFile(kf);
                if (!kfFile.open(QIODevice::ReadOnly)) continue;
                const QByteArray keepHash = QCryptographicHash::hash(kfFile.readAll(),
                                                                     QCryptographicHash::Sha256);
                kfFile.close();
                if (keepHash == subHash) { same = true; break; }
            }
            if (!same) continue;

            const QString dupDir = QDir(subDir).filePath(QStringLiteral("duplicate"));
            const dupmove::Result r = dupmove::moveIntoDuplicate(sf, dupDir);
            if (r.ok) {
                ++moved;
                logDetail(QStringLiteral("[%1] Duplicate resource: %2 -> %3")
                            .arg(nowStr(), sf, r.targetPath));
            } else {
                logLine(QStringLiteral("[%1] Resource deduplication failed: %2").arg(nowStr(), r.error), true, 3);
            }
        }
    }
    return moved;
}

/* ==========================================================================
 * Completely duplicate pictures: first move into duplicate according to the collection direction, and then adjust the ownership after manual decision-making.
 * ========================================================================== */

static QString dirPairKeyOf(const QString &a, const QString &b)
{
    /* There is only one implementation: see folderscope::pairKey (direction/case/delimiters are all normalized) */
    return folderscope::pairKey(a, b);
}

/*
 * Whether the two pictures are **identical at the pixel level** (not "similar", but every pixel is equal).
 *
 * Used in the final determination of complete duplication: the hash can only show that "the file bytes were once the same",
 * The hash in tscch may have expired. Here’s a walkthrough of production alignment + pixel comparison
 * (Threshold 0.0), ratio == 0 is truly the same.
 *
 * When decoding fails, false is returned - it is better not to move the file than to guess.
 */
void ImageDeduplicateWindow::autoMoveExactDuplicates()
{
    m_exactDupMoves.clear();
    m_autoDupFinalized = false;

    // Only done in normal (immediate) mode: Deferred files must be left in place for comparison
    if (m_fileOpMode != FileOpMode::Immediate || m_importSessionActive)
        return;
    /*
     * Only exact duplicates of "directory direction determined" are processed.
     *
     * When there is no collection relationship (directory-level judgment None,
     * or the user jumped), the pair is NOT moved automatically: it belongs to
     * the "single similar pair" category where the two pictures are identical
     * but the user decides which copy to keep (by folder ownership, file name,
     * or personal habit).
     * This type of pair will be normally built into the list by the user remove A / remove B.
     */
    if (m_exactDupCandidates.isEmpty())
        return;
    if (m_folderKeep.isEmpty()) {
        /*
         * There are candidates with the same bytes, but none in either direction (the directory level judgment is "no collection relationship",
         * Or all users have jump). This case is not automatically moved by design - it is up to the user which copy to keep.
         * But it must be said: otherwise the user will only see "completely duplicated without moving", and I don't know if it has not been judged.
         * It is still judged as "no collection relationship".
         */
        logDetail(QStringLiteral("[%1] Complete duplicate (same bytes): %2 pair candidate, but no collection direction -> not automatically moved, leaving the user to confirm pair by pair")
                    .arg(nowStr()).arg(m_exactDupCandidates.size()));
        return;
    }

    for (const QPair<int, int> &cand : std::as_const(m_exactDupCandidates)) {
        const int ia = cand.first;
        const int ib = cand.second;
        if (ia < 0 || ib < 0 || ia >= (int)m_files.size() || ib >= (int)m_files.size())
            continue;
        if (m_files[ia].inDuplicate || m_files[ib].inDuplicate)
            continue;

        const QString da = topDirPathOfFile(ia);
        const QString db = topDirPathOfFile(ib);
        const QString key = dirPairKeyOf(da, db);
        if (key.isEmpty())
            continue;

        const QString keep = m_folderKeep.value(key);
        if (keep.isEmpty())
            continue;   // There is no collection direction: the single comparison in §6 is left to the user to choose

        int keepIdx = -1, moveIdx = -1;
        bool keepIsA = true;
        if (da == keep) {
            keepIdx = ia; moveIdx = ib; keepIsA = true;
        } else if (db == keep) {
            keepIdx = ib; moveIdx = ia; keepIsA = false;
        } else {
            continue;
        }

        ExactDupMove mv;
        mv.dirKey = key;
        mv.keepIsA = keepIsA;
        mv.keepFileIdx = keepIdx;
        mv.movedFileIdx = moveIdx;

        // Move files directly: This pair will not be included in the picture list, and there is no pair status to maintain.
        if (moveToDuplicate(moveIdx, nullptr)) {
            mv.moved = true;
            markRelatedPairsValidState(m_files[moveIdx], nullptr, false);
            m_exactDupMoves << mv;
        } else {
            logDetail(QStringLiteral("[%1] Complete repeat move failed (leave it as is): %2")
                        .arg(nowStr(), m_files[moveIdx].originalPath), true, 3);
        }
    }

    if (!m_exactDupMoves.isEmpty()) {
        logDetail(QStringLiteral("[%1] Exact duplicate: %2 has been moved into duplicate according to the collection direction (does not enter the picture comparison list)")
                    .arg(nowStr()).arg(m_exactDupMoves.size()));
    }
}

/*
 * After manually determining the direction, delete the exact duplicate pair "now has direction" from the list and move it away.
 *
 * Why this step is needed: Pair creation occurs during the scanning phase, when the manual directory pair has no direction yet.
 * So their exact duplicate pairs are created as usual (left to the user's choice). After the user selects keep A/B,
 * These pairs will have clear ownership, and then let them stay in the list for the user to confirm one by one and repeat.
 *
 * Only handle SHA256 identical (byte-level) pairs.
 *
 * The kind with the same pixels but different bytes (pix==0, such as lossless recoding) [not here] processing: their
 * The reserved side should be determined by the file size rather than the collection direction (see on_btn_auto_rm_clicked
 * pixelIdentical branch), so the "user's auto remove action" is executed uniformly, and the program is not allowed
 * Move it according to the direction yourself - see the instructions in finishFolderDecisionsAndBuildPairs for details.
 */
int ImageDeduplicateWindow::pruneDirectedExactDuplicates()
{
    if (m_folderKeep.isEmpty())
        return 0;
    if (m_fileOpMode != FileOpMode::Immediate || m_importSessionActive)
        return 0;

    int moved = 0;
    std::shared_ptr<PairInfo> curPair;
    {
        std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
        if (m_currentIndex >= 0 && m_currentIndex < (int)m_pairs.size())
            curPair = m_pairs[m_currentIndex];
    }
    std::vector<std::shared_ptr<PairInfo>> kept;
    kept.reserve(m_pairs.size());

    for (const auto &pi : std::as_const(m_pairs)) {
        if (!pi) continue;

        int ia = -1, ib = -1;
        {
            std::lock_guard<std::mutex> lkState(pi->stateMutex);
            ia = pi->idxA;
            ib = pi->idxB;
        }
        if (ia < 0 || ib < 0 || ia >= (int)m_files.size() || ib >= (int)m_files.size()) {
            kept.push_back(pi);
            continue;
        }

        const QString keep = folderKeepDirFor(ia, ib);
        const bool exact = shaIsNonZero(m_files[ia])
                           && m_files[ia].sameContentAs(m_files[ib]);
        if (keep.isEmpty() || !exact) {
            kept.push_back(pi);    // No direction (user jump) or not the same bytes -> stay in the list
            continue;
        }

        const QString da = topDirPathOfFile(ia);
        const QString db = topDirPathOfFile(ib);
        int keepIdx = -1, moveIdx = -1;
        bool keepIsA = true;
        if (da == keep) {
            keepIdx = ia; moveIdx = ib; keepIsA = true;
        } else if (db == keep) {
            keepIdx = ib; moveIdx = ia; keepIsA = false;
        } else {
            kept.push_back(pi);
            continue;
        }

        if (!moveToDuplicate(moveIdx, nullptr)) {
            kept.push_back(pi);    // Keep it if you can't move it. Don't make the list inconsistent with the disk.
            continue;
        }

        ExactDupMove mv;
        mv.dirKey = dirPairKeyOf(da, db);
        mv.keepIsA = keepIsA;
        mv.keepFileIdx = keepIdx;
        mv.movedFileIdx = moveIdx;
        mv.moved = true;
        m_exactDupMoves << mv;
        ++moved;

        // Other pairs that reference the same file will also be invalidated (otherwise the list will still show Pending, and when you click on it, it will be an empty image)
        markRelatedPairsValidState(m_files[moveIdx], pi, false);
    }

    if (moved > 0) {
        m_pairs = std::move(kept);
        /*
         * Everything changes when the mark is pressed, but "which pair the user is looking at" should not change:
         * Press shared_ptr to retrieve its new subscript (cannot be found = the current pair itself has been deleted,
         * It can only be left to the caller for relocation).
         * In the past, m_currentIndex = -1 was directly used here, so "after setting the directory direction" would always jump to another location.
         */
        std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
        int keepIndex = -1;
        if (curPair) {
            for (int i = 0; i < (int)m_pairs.size(); ++i) {
                if (m_pairs[i] == curPair) { keepIndex = i; break; }
            }
        }
        m_currentIndex = keepIndex;
        logDetail(QStringLiteral("[%1] After the direction is determined: %2 has moved the complete duplicate into duplicate (no longer enters the comparison list)")
                    .arg(nowStr()).arg(moved));
    }
    return moved;
}

/*
 * [Cancelled] Automatic relocation of the same pixels (pix==0) - original autoRemovePixelIdenticalPairs()
 *
 * In the past, after the scan was completed/the directory direction was determined, the pairs pix==0 were moved directly in the collection direction.
 * duplicate (the reason is that the same pair as SHA256 belongs to the same level of "exact duplication").
 *
 * This is no longer done: for pairs with the same pixels but different bytes, which side to keep depends on **file size**
 * (The larger one may only have redundant information or have been re-encoded), and "keep according to size" and "keep according to collection direction"
 * When the collection is larger, the opposite conclusion will be drawn - the program selects for the user, and if the wrong pair is selected, the
 * Removed from comparison list, no chance to correct later.
 *
 * Therefore, this batch of pairs will always stay in the comparison list and be processed uniformly by the user's auto remove
 * (See pixelIdentical branch of on_btn_auto_rm_clicked):
 * Uncheck Ignore Size -> keep the small one; check Ignore Size -> permanently delete B (check this if you want to keep the collection).
 *
 * The pair autoResolved=false processed in this way will be included in finalizeExactDuplicateOwnership
 * The statistics of "Which side of the two directories has been moved more" is calculated as **user action**; while the hash is the same and the program is moved in the direction
 * That batch is still recorded separately in m_exactDupMoves, and there is no confusion between the two parties.
 */
void ImageDeduplicateWindow::finalizeExactDuplicateOwnership(bool uiRefresh)
{
    if (m_autoDupFinalized || m_exactDupMoves.isEmpty())
        return;
    m_autoDupFinalized = true;

    /*
     * Trigger timing: window close/enter next round (clearState). The caller is responsible for holding
     * m_mutex (shared) and currentIndexMutex - both entrances come in under these two locks,
     * It is consistent with the original call in showNoMorePairs.
     */

    /*
     * Statistical caliber: only the pairs processed [manually] by users in ImageDeduplicateWindow are counted.
     * The batch that is completely repeated is automatically removed by the program according to the initial direction. Counting them will make "too much is deleted"
     * It becomes the program itself and its own results - Prompt word 4.2 is about the offset caused by human decision-making.
     * (This batch of pairs is not in m_pairs at all, so the statistics here naturally only include artificial pairs.)
     *
     * first = The number of removals on the collection/retention side, second = The number of removals on the subset side.
     */
    QHash<QString, QPair<int, int>> deleted;
    for (const shared_ptr<PairInfo> &p : std::as_const(m_pairs)) {
        if (!p) continue;
        int st = 0, ia = -1, ib = -1;
        bool autoResolved = false;
        quint8 mask = 0;
        {
            std::lock_guard<std::mutex> lkState(p->stateMutex);
            st = int(p->state);
            ia = p->idxA;
            ib = p->idxB;
            autoResolved = p->autoResolved;
            mask = p->removedMask;
        }
        /*
         * The superposition state (InvalidA + RemovedB) should also be counted: on which side the deletion was done by the user himself
         * (Delete "the other side" in the filter), but this pair also failed because of the anchor point.
         * In the past, only RemovedA/B/Both was recognized, and such actions would be missed entirely.
         */
        const bool invalidPair = isInvalidPairState(PairState(st));
        if (invalidPair) {
            if (mask == 0) continue;        // Pure failure: This pair has no action
        } else if (st != RemovedA && st != RemovedB && st != RemovedBoth) {
            continue;
        }
        // Automatic removal by the program does not count as "human decision-making", see PairInfo::autoResolved
        if (autoResolved) continue;
        if (ia < 0 || ib < 0 || ia >= (int)m_files.size() || ib >= (int)m_files.size())
            continue;

        const QString da = topDirPathOfFile(ia);
        const QString db = topDirPathOfFile(ib);
        const QString key = dirPairKeyOf(da, db);
        if (key.isEmpty()) continue;

        /*
         * Only the manual decisions of "this directory to itself" are counted.
         *
         * key is made up of the two top-level directories to which this pair of files belongs, so the deletion of A↔B will only
         * Accumulated to the name A↔B, the choice of A↔C will not affect it at all - this is what 4.2 wants
         * "The similarity between the two folders determines which one has been moved less."
         *
         * Directory pairs without collection direction would not have complete duplicates and will be automatically removed (see
         * autoMoveExactDuplicates's early exit), so there is no keep here and it will be skipped directly.
         */
        const QString keep = m_folderKeep.value(key);
        if (keep.isEmpty()) continue;
        // After positioning, the collection side is at the A position; press "collection side/subset side" instead of the literal A/B to avoid being affected by the positioning
        const bool aIsKeep = (da == keep);

        auto &slot = deleted[key];
        auto bumpKeep = [&]() { ++slot.first; };
        auto bumpSub  = [&]() { ++slot.second; };

        if (invalidPair) {
            // Overlay state: Accounting based on "Which side of the pair was deleted" (bit 1=A, bit 2=B)
            if (mask & 1) { if (aIsKeep) bumpKeep(); else bumpSub(); }
            if (mask & 2) { if (aIsKeep) bumpSub(); else bumpKeep(); }
        } else if (st == RemovedA) {
            if (aIsKeep) bumpKeep(); else bumpSub();
        } else if (st == RemovedB) {
            if (aIsKeep) bumpSub(); else bumpKeep();
        } else {   // RemovedBoth: counts both sides
            bumpKeep();
            bumpSub();
        }
    }

    int restored = 0;
    for (const ExactDupMove &mv : std::as_const(m_exactDupMoves)) {
        if (!mv.moved) continue;

        const auto it = deleted.constFind(mv.dirKey);
        const int delKeep = (it == deleted.constEnd()) ? 0 : it.value().first;
        const int delSub  = (it == deleted.constEnd()) ? 0 : it.value().second;

        // The collection side has been deleted more -> It means that the user actually wants to keep the subset side and move the completely duplicate attributes there.
        if (foldercompare::decideExactDupRestore(delKeep, delSub, /*folderKeepIsA=*/true)
            != foldercompare::ExactDupAction::RestoreToSubset)
            continue;

        if (mv.movedFileIdx < 0 || mv.movedFileIdx >= (int)m_files.size()) continue;
        if (!m_files[mv.movedFileIdx].inDuplicate) continue;   // No longer in duplicate

        if (!restoreFromDuplicate(mv.movedFileIdx, nullptr)) {
            logLine(QStringLiteral("[%1] Complete repeat migration failed: %2")
                        .arg(nowStr(), m_files[mv.movedFileIdx].originalPath), true, 3);
            continue;
        }
        ++restored;

        /*
         * Just relocating the files is not enough: the copy on the collection side is still in place, and the same set of works exists in both directories at the same time.
         * Since the attribution has been changed to the subset side, the collection side’s share should go to duplicate - this is the "collection of works".
         *
         * But expulsion [cannot] directly join the team here: restoreFromDuplicate returns true only represents
         * "Operation accepted", physical rename is executed serially in the background. Each of them joined the team in the previous two steps. Once
         * The physical relocation failed but the eviction was successful. The subset's share is still in duplicate, and the original reserved share has also entered.
         * duplicate - The entire set of works disappears from the workspace.
         * Now register the eviction and hang it on the physical success callback of the relocation (handleFileOpResult);
         * If the relocation fails or the data is updated, the expulsion will be given up and both copies will be left in place.
         */
        if (mv.keepFileIdx >= 0 && mv.keepFileIdx < (int)m_files.size()
            && !m_files[mv.keepFileIdx].inDuplicate) {
            m_pendingEvictAfterRestore.insert(mv.movedFileIdx, mv.keepFileIdx);
        }
    }

    if (restored > 0) {
        logDetail(QStringLiteral("[%1] Full duplication attribution adjustment: Move back %2 Zhang to the subset side"
                               "(The collection side will be moved to duplicate after the relocation is completed)")
                    .arg(nowStr()).arg(restored));
        if (uiRefresh)
            rebuildPairList();
    } else if (!m_exactDupMoves.isEmpty()) {
        logDetail(QStringLiteral("[%1] Complete duplication attribution unchanged: manual decision-making is not biased towards the subset side")
                    .arg(nowStr()));
    }
}

bool ImageDeduplicateWindow::isFolderCompareMode() const
{
    for (const FileEntry &fe : std::as_const(m_files)) {
        if (fe.internalMode == static_cast<int>(InternalDedup::AcrossTopDirs))
            return true;
    }
    return false;
}

/* Whether the file "directly belongs" to the top-level subdirectory (only in this layer, excluding pictures in subdirectories) */
/* isDirectChildOfDir Deleted: jump in directory mode is no longer filtered by "direct pictures".
 * It will block all pairs nested deeper in the top-level subdirectory (actually the root cause of "0 pairs skipped"). */

void ImageDeduplicateWindow::jumpPendingPairs(const QVector<int> &pairIndices)
{
    if (pairIndices.isEmpty())
        return;

    if (blockedByFolderDecision(QStringLiteral("jump")))
        return;

    /*
     * Filter status: Here is "Mark the selected lines as jumped".
     *
     * Give it directly to filterBatchAction (Skip) - it knows which card is on the "other side" of the filter,
     * And the deleted side of the pair will be undoed first (change a remove B pair to jumped,
     * The files must be moved back). In the past, this path only encountered Pending in the screening, and almost all the screening members were
     * InvalidA (the anchor point has been deleted), so "jump and removed B have no response, so we can only restore Pending first."
     *
     * Different from Jump These Files/Folders in the menu: For the two, click "Include this picture/these two directories"
     * Circle range will affect pairs outside the filtered list, so it is still disabled under filtering.
     */
    if (m_filter.active) {
        filterBatchAction(pairIndices, ActionRecord::Skip);
        return;
    }

    QVector<int> ordered = pairIndices;
    std::sort(ordered.begin(), ordered.end());
    ordered.erase(std::unique(ordered.begin(), ordered.end()), ordered.end());

    int jumped = 0;
    int untouched = 0;
    {
        std::shared_lock<std::shared_mutex> lk(m_mutex);
        MMutexScope mScope(g_iwdMMutexDepth);

        for (int idx : std::as_const(ordered)) {
            if (idx < 0 || idx >= (int)m_pairs.size()) continue;
            shared_ptr<PairInfo> p = m_pairs[idx];
            if (!p) continue;

            std::lock_guard<std::mutex> lkState(p->stateMutex);
            /*
             * Only touch Pending. Already done with remove [not a single file is moved]:
             * Skip branch of applyActionToPair restoreIfNeeded - move in
             * Moving the duplicate file back is equivalent to erasing the user's remove decision.
             * The ones that are already Invalid will not be touched (they will go back to the pair that caused the problem and modify them).
             */
            if (p->state != PairState::Pending) {
                ++untouched;
                continue;
            }
            applyActionToPair(p, ActionRecord::Skip);
            ++jumped;
        }
    }

    if (jumped == 0) {
        createFloatingLabel(this, QStringLiteral("There is no Pending in the selected %1 pair, and there is nothing to skip.")
                                      .arg(ordered.size()));
        logLine(QStringLiteral("[%1] Skip pending: selected %2 pair(s), none pending").arg(nowStr()).arg(ordered.size()));
    logDetail(QStringLiteral("[%1] Jump Pendings: Select the %2 pair, of which 0 pairs are Pending")
                    .arg(nowStr()).arg(ordered.size()), true);
        return;
    }

    /*
     * Closing and batch operations are the same: state changes may affect each other (for example, after a certain pair is skipped,
     * The other pairs in the same file remain Pending - Skip (the sibling pairs are not changed, just the standard ending is used here).
     */
    {
        std::shared_lock<std::shared_mutex> lk(m_mutex);
        MMutexScope mScope(g_iwdMMutexDepth);
        std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
        finalizePairStateChange(DuplicatePairListView::ScrollNever);
        // If the currently displayed pair is also skipped, go directly to the next one Pending
        advanceToNextPendingAfterBatch();
    }

    logDetail(QStringLiteral("[%1] Jump Pendings: Select the %2 pair and skip the %3 pair (the remove / expired %4 pair remains intact)")
                .arg(nowStr()).arg(ordered.size()).arg(jumped).arg(untouched), true);
    logLine(QStringLiteral("[%1] Skip pending: %3/%2 pair(s) skipped").arg(nowStr()).arg(ordered.size()).arg(jumped));
    createFloatingLabel(this, QStringLiteral("The %1 pair has been skipped (only Pending%2 is processed)")
                                  .arg(jumped)
                                  .arg(untouched > 0
                                           ? QStringLiteral(", and the other pair %1 has been processed and has not been changed.").arg(untouched)
                                           : QString()));
}

void ImageDeduplicateWindow::jumpForPair(int pairIndex, JumpScope scope)
{
    /*
     * In the filtered state Jump is meaningless and harmful: its scope is "all pairs containing this image"/
     * "All pairs between these two directories" will mark the pairs outside the filtered list as Skipped,
     * Users will be confused when they look back and see a bunch of unprocessed Skipped. To skip, press space in the filter to skip a single pair.
     */
    if (m_filter.active) {
        createFloatingLabel(this, QStringLiteral("Jump cannot be used in the filtering state. Please click finished to exit first."));
        logDetail(QStringLiteral("[%1] Ignore Jump in filtering state").arg(nowStr()));
        return;
    }

    /*
     * Unified implementation of Jump. All three scopes are resident, and there is no need to switch between "normal mode/directory mode":
     *
     *   scope = File ("Jump This File")
     * Skip [all duplicate pairs that have not been processed and A or B is this picture].
     * The same picture may appear in multiple pair at the same time (it is similar to several pictures),
     * Since the user has decided "I want to keep this picture", there is no need to look at these pairs anymore.
     * Which picture to use as the anchor point: press the currently displayed picture on the screen (the one you switched with the space/left and right keys),
     * Other rows (rows not displayed in the right-click menu) are all on the A side.
     *
     *   scope = TwoFiles ("Jump These Two Files")
     * Skip all unprocessed pairs [any one of A or B appears in it].
     * This is a one-time expression of "I don't want to see these two pictures again":
     * In the past, you could only switch to A and jump once, switch back to B and jump again, and it would stop in place the second time.
     *
     *   scope = Folders ("Jump These Folders")
     * Skip all unprocessed pairs (including both directions) [between the direct parent directories of the two pictures].
     * Example: The current pair is D/fa/sub_f1/p.png ↔ D/fb/sub_f1/p2.png,
     * Only jump the pairs between D/fa/sub_f1 ↔ D/fb/sub_f1;
     * D/fa/sub_f2 (other subdirectories in the same layer) and deeper sub_f1/sub_f1_2 will not jump.
     *
     * Use [direct parent directory] for scope instead of top-level subdirectory: filtering by top-level subdirectory will nest one level
     * Circle all the pairs (the range is ridiculously large, and you can skip thousands of pairs with just one click); filter by "direct pictures" and
     * All nested pairs will be missed (actually measured "0 pairs skipped"). The direct parent directory is exactly what the user sees
     * "these two folders".
     */
    QElapsedTimer tm;
    tm.start();


    std::shared_lock<std::shared_mutex> lk(m_mutex);
    MMutexScope mScope(g_iwdMMutexDepth);   // displayPairByIndex will judge again as needed, see applyActionToCurrentPair

    shared_ptr<PairInfo> target;
    {
        std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
        if (pairIndex < 0 || pairIndex >= (int)m_pairs.size())
            return;
        target = m_pairs[pairIndex];
    }
    if (!target) return;

    if (blockedByFolderDecision(QStringLiteral("jump")))
        return;

    // Normalization: Windows Case/separator differences cannot affect "whether they are the same picture/same directory"
    auto norm = [](const QString &p) {
        return QDir::cleanPath(QDir::fromNativeSeparators(p)).toLower();
    };
    auto parentDirOf = [this](int fileIdx) -> QString {
        if (fileIdx < 0 || fileIdx >= (int)m_files.size())
            return QString();
        const QString p = m_files[fileIdx].currentPath;
        if (p.isEmpty())
            return QString();
        return QDir::cleanPath(QFileInfo(p).absolutePath()).toLower();
    };
    auto pathOf = [this, &norm](int fileIdx) -> QString {
        if (fileIdx < 0 || fileIdx >= (int)m_files.size())
            return QString();
        return norm(m_files[fileIdx].currentPath);
    };

    const bool isCurrentPair = (pairIndex == m_currentIndex);

    /*
     * Anchor point: File scope is one picture (currently displayed side / A), TwoFiles is two pictures.
     * Folders does not use the anchor path, anchorFileIdx is only used for logging.
     */
    int anchorFileIdx = target->idxA;
    QSet<QString> anchorPaths;
    auto fileIdxValid = [this](int i) { return i >= 0 && i < (int)m_files.size(); };

    if (scope == JumpScope::File) {
        anchorFileIdx = isCurrentPair ? (m_showingA ? target->idxA : target->idxB)
                                      : target->idxA;
        const QString p = pathOf(anchorFileIdx);
        if (p.isEmpty()) return;
        anchorPaths.insert(p);
    } else if (scope == JumpScope::TwoFiles) {
        const QString pa = pathOf(target->idxA);
        const QString pb = pathOf(target->idxB);
        if (pa.isEmpty() && pb.isEmpty()) return;
        if (!pa.isEmpty()) anchorPaths.insert(pa);
        if (!pb.isEmpty()) anchorPaths.insert(pb);
        if (fileIdxValid(target->idxA))      anchorFileIdx = target->idxA;
        else if (fileIdxValid(target->idxB)) anchorFileIdx = target->idxB;
        else                                 return;
    } else if (!fileIdxValid(anchorFileIdx)) {
        if (!fileIdxValid(target->idxB)) return;
        anchorFileIdx = target->idxB;
    }
    if (!fileIdxValid(anchorFileIdx)) return;

    QString curDirA, curDirB;
    bool effectiveFoldersScope = (scope == JumpScope::Folders);
    if (effectiveFoldersScope) {
        curDirA = parentDirOf(target->idxA);
        curDirB = parentDirOf(target->idxB);
        if (curDirA.isEmpty() || curDirB.isEmpty() || curDirA == curDirB) {
            /*
             * The two pictures are in the same directory (theoretically they will not appear in the directory pair, but "directly placed in the input root directory"
             * It is possible under such a structure): Directory level jump cannot be started, and it degenerates into single picture jump.
             * At least it won't be nothing.
             */
            effectiveFoldersScope = false;
            const QString p = pathOf(target->idxA);
            if (p.isEmpty()) return;
            anchorPaths.insert(p);
            logDetail(QStringLiteral("[%1] Jump These Folders Degradation: Two pictures are in the same directory (%2), click single picture to jump")
                        .arg(nowStr(),
                             curDirA.isEmpty() ? QStringLiteral("<root directory>") : curDirA));
        }
    }

    /*
     * Scan once and collect the "pairs to be jumped" and the "direct parent directory of each pair" at the same time.
     * The parent directory is only counted once (previously each pair was counted twice cleanPath), 35k can save a lot of string operations this time.
     */
    QVector<int> touched;
    for (int i = 0; i < (int)m_pairs.size(); ++i) {
        shared_ptr<PairInfo> p = m_pairs[i];
        if (!p) continue;

        int ia = -1, ib = -1;
        {
            // Read only the status and subscript first. If you really want to do something with it later, re-lock and confirm.
            std::lock_guard<std::mutex> lkState(p->stateMutex);
            if (p->state != PairState::Pending) continue;
            ia = p->idxA;
            ib = p->idxB;
        }
        if (ia < 0 || ia >= (int)m_files.size() || ib < 0 || ib >= (int)m_files.size())
            continue;

        if (effectiveFoldersScope) {
            const QString da = parentDirOf(ia);
            const QString db = parentDirOf(ib);
            // Scope determination and directory level remove share the same implementation (folderscope.h, with single test)
            if (!folderscope::inFolderPair(curDirA, curDirB, da, db))
                continue;   // Other subdirectories at the same level / deeper nesting / pairs between other directories will not be jumped
        } else {
            if (!anchorPaths.contains(pathOf(ia)) && !anchorPaths.contains(pathOf(ib)))
                continue;
        }

        std::lock_guard<std::mutex> lkState(p->stateMutex);
        if (p->state != PairState::Pending) continue;   // It was modified by other threads during the period
        applyActionToPair(p, ActionRecord::Skip);
        touched << i;
    }
    const qint64 tScan = tm.elapsed();

    for (int i : std::as_const(touched))
        refreshPairListRow(i);
    const qint64 tList = tm.elapsed();

    const QString scopeName = effectiveFoldersScope ? QStringLiteral("folders")
                             : (scope == JumpScope::TwoFiles ? QStringLiteral("two-files")
                                                             : QStringLiteral("file"));
    logDetail(QStringLiteral("[%1] jump(%2) by %3: %4 pair(s) skipped")
                .arg(nowStr(), scopeName, m_files[anchorFileIdx].currentPath)
                .arg(touched.size()));

    createFloatingLabel(this,
                        effectiveFoldersScope
                            ? QStringLiteral("The %1 pair (between these two directories) has been skipped").arg(touched.size())
                            : (scope == JumpScope::TwoFiles
                                   ? QStringLiteral("The %1 pair has been skipped (including these two pictures)").arg(touched.size())
                                   : QStringLiteral("Skipped %1 pair (containing this image)").arg(touched.size())));

    /*
     * If the current pair is no longer Pending, move to the next pending pair——
     * It makes no sense for the screen to stop on a pair of "just judged to be Skipped" pictures.
     *
     * Note that the judgment condition is "It's not Pending yet", not "I skipped it this time":
     * First switch to A and jump once (this pair becomes Skipped), then switch back to B and jump for the second time.
     * This pair is no longer Pending - in the past, the condition was "whether to skip it this time".
     * So after the second execution, it stopped where it was, and I had to manually click on the next pair.
     */
    bool currentStillPending = false;
    if (isCurrentPair) {
        std::lock_guard<std::mutex> lkState(target->stateMutex);
        currentStillPending = (target->state == PairState::Pending);
    }

    int nextIndex = -1;
    if (isCurrentPair && !currentStillPending) {
        std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
        nextIndex = findNextPending();
        if (nextIndex >= 0 && nextIndex < (int)m_pairs.size())
            displayPairByIndex(nextIndex, m_dataEpoch);
        else
            showNoMorePairs();
    } else {
        syncPairListSelection(DuplicatePairListView::ScrollNever);
    }

    const qint64 total = tm.elapsed();
    if (total > 150) {
        logDetail(QStringLiteral("[Slow operation] jump(%1) Total %2ms | Scan %3 List %4 Rest %5")
                    .arg(scopeName)
                    .arg(total).arg(tScan).arg(tList - tScan)
                    .arg(total - tList), true);
    }
}

void ImageDeduplicateWindow::removeFolders(int pairIndex, int side)
{
    /*
     * folder level remove: "All unprocessed pairs between these two directories", scope and
     * jumpForPair(foldersScope=true) is completely consistent - the [direct parent directory] of each of the two pictures,
     * Contains two directions. The only difference is that the action is "delete" instead of "skip".
     *
     * side: 0 = delete these pictures that fall in the A side directory, 1 = pictures that fall in the B side directory, 2 = delete both sides.
     * Why press "Directory" instead of "A/B bit of each pair": Positioning (collection priority) will make the same picture appear in different
     * If the pair appears at A or B, bitwise deletion will delete the wrong edge. The user clicked on "the pictures in this folder that participate in the comparison".
     */
    if (m_filter.active) {
        createFloatingLabel(this, QStringLiteral("Directory level remove cannot be used in the filtering state. Please click finished to exit first."));
        logDetail(QStringLiteral("[%1] Ignore directory level remove in filtering state").arg(nowStr()));
        return;
    }
    if (side != 0 && side != 1 && side != 2)
        return;

    QElapsedTimer tm;
    tm.start();

    std::shared_lock<std::shared_mutex> lk(m_mutex);
    MMutexScope mScope(g_iwdMMutexDepth);

    shared_ptr<PairInfo> target;
    {
        std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
        if (pairIndex < 0 || pairIndex >= (int)m_pairs.size())
            return;
        target = m_pairs[pairIndex];
    }
    if (!target) return;

    if (blockedByFolderDecision(QStringLiteral("folder remove")))
        return;

    auto parentDirOf = [this](int fileIdx) -> QString {
        if (fileIdx < 0 || fileIdx >= (int)m_files.size())
            return QString();
        const QString p = m_files[fileIdx].currentPath;
        if (p.isEmpty())
            return QString();
        return QDir::cleanPath(QFileInfo(p).absolutePath()).toLower();
    };

    int ia = -1, ib = -1;
    {
        std::lock_guard<std::mutex> lkState(target->stateMutex);
        ia = target->idxA;
        ib = target->idxB;
    }
    const QString dirA = parentDirOf(ia);
    const QString dirB = parentDirOf(ib);
    if (dirA.isEmpty() || dirB.isEmpty() || dirA == dirB) {
        createFloatingLabel(this, QStringLiteral("The two pictures are in the same directory; no directory containment relation exists."));
        logDetail(QStringLiteral("[%1] Directory level remove Skip: two pictures in the same directory (%2)")
                    .arg(nowStr(), dirA.isEmpty() ? QStringLiteral("<empty>") : dirA));
        return;
    }

    /*
     * The first step: read-only scan to collect "which pairs need to be moved and which side of each pair should be deleted".
     * Don’t do it directly in this pass - changing the status while traversing will make markRelatedPairsValidState
     * If the pair that has not yet had a turn is changed to Invalid, the subsequent judgment will be completely messed up.
     */
    struct Hit { shared_ptr<PairInfo> p; ActionRecord::Type type; };
    QVector<Hit> hits;
    for (const shared_ptr<PairInfo> &p : std::as_const(m_pairs)) {
        if (!p) continue;

        int a = -1, b = -1;
        {
            std::lock_guard<std::mutex> lkState(p->stateMutex);
            if (p->state != PairState::Pending) continue;
            a = p->idxA;
            b = p->idxB;
        }
        if (a < 0 || a >= (int)m_files.size() || b < 0 || b >= (int)m_files.size())
            continue;

        const QString da = parentDirOf(a);
        const QString db = parentDirOf(b);
        if (!folderscope::inFolderPair(dirA, dirB, da, db))
            continue;

        const int removeSide = folderscope::removeSideFor(dirA, dirB, da, side);
        if (removeSide < 0)
            continue;
        const ActionRecord::Type t = (removeSide == 2) ? ActionRecord::RemoveBoth
                                  : (removeSide == 0) ? ActionRecord::RemoveA
                                                      : ActionRecord::RemoveB;

        hits.push_back(Hit{p, t});
    }

    if (hits.isEmpty()) {
        createFloatingLabel(this, QStringLiteral("There are no unhandled pairs between these two directories"));
        logDetail(QStringLiteral("[%1] Directory level remove: There is no Pending pair between the two directories (%2 ↔ %3)")
                    .arg(nowStr(), dirA, dirB));
        return;
    }

    /* Step 2: Apply one by one (reconfirm before each pair of applications it is still Pending) */
    QVector<int> changedRows;
    int applied = 0;
    for (const Hit &h : std::as_const(hits)) {
        std::lock_guard<std::mutex> lkState(h.p->stateMutex);
        if (h.p->state != PairState::Pending) continue;
        applyActionToPair(h.p, h.type, &changedRows);
        ++applied;
    }

    /*
     * remove will make other pairs "referring to the same file" become Invalid, and the affected lines are far more than hits——
     * Therefore, the whole table must be finished here, and you cannot just brush the hit rows (the same set as applyBatchAction).
     */
    {
        std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
        finalizePairStateChange(DuplicatePairListView::ScrollNever);
        advanceToNextPendingAfterBatch();
    }

    const QString sideName = (side == 0) ? QStringLiteral("A side directory")
                                         : (side == 1 ? QStringLiteral("B side directory")
                                                      : QStringLiteral("both sides"));
    logDetail(QStringLiteral("[%1] Directory level remove(%2): hit %3 pair, actually processed %4 pair [%5 ↔ %6]")
                .arg(nowStr(), sideName).arg(hits.size()).arg(applied).arg(dirA, dirB), true);
    logLine(QStringLiteral("[%1] Remove folders: %2/%3 pair(s) processed")
                .arg(nowStr()).arg(applied).arg(hits.size()));
    createFloatingLabel(this, QStringLiteral("Processed by directory %1 pair (%2)").arg(applied).arg(sideName));

    const qint64 total = tm.elapsed();
    if (total > 500) {
        logDetail(QStringLiteral("[Slow operation] Directory level remove total %1ms (hit %2 pair)")
                    .arg(total).arg(hits.size()), true);
    }
}

void ImageDeduplicateWindow::on_btn_jump_this_file_clicked()
{
    /* Q key: Keep the original semantics - jump to the directory in directory mode, jump to the single image in normal mode */
    int idx = -1;
    {
        std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
        idx = m_currentIndex;
    }
    jumpForPair(idx, isFolderCompareMode() ? JumpScope::Folders : JumpScope::File);
}

/* ==========================================================================
 * Filter: Delete the entire family of "this picture + all versions similar to it" at once
 *
 * Semantics:
 * · When entering, immediately drop the "action selected when entering" to the original pair (remove A / B / both),
 * No longer delayed until exit;
 * · The list only lists "other" pairs, the anchor point of each row is nailed to the A position, and the only action is to delete B;
 * · It can be operated as long as B is still alive, regardless of the status of this pair;
 * · If there are no other members, the filter will not be entered and the action + prompt + jump to the next pair will be executed directly.
 * ========================================================================== */

bool ImageDeduplicateWindow::filterMemberUsable(const std::shared_ptr<PairInfo> &p,
                                                int anchorFile) const
{
    /* The caller must already hold p->stateMutex: here to read idxA/idxB, and they will be translated by swapPairSides */
    if (!p) return false;
    if (anchorFile < 0 || anchorFile >= (int)m_files.size()) return false;

    const bool anchorIsA = (p->idxA == anchorFile);
    const bool anchorIsB = (p->idxB == anchorFile);
    if (!anchorIsA && !anchorIsB) return false;   // No anchor points

    const int otherIdx = anchorIsA ? p->idxB : p->idxA;
    if (otherIdx < 0 || otherIdx >= (int)m_files.size()) return false;
    if (otherIdx == anchorFile) return false;

    /*
     * The only condition: **The other side is still**.
     *
     * The only operation in the filter that will move the file is "delete the other side of this line" (the anchor point is at the moment of entering the filter)
     * It has been processed according to the action selected by the user). So whether it can be operated only depends on whether that side is still there——
     * The pair itself is Pending, InvalidA (the anchor point was deleted), RemovedB (deleted last time),
     * Even RemovedBoth, as long as there is a living similar picture, it must be able to be dealt with.
     *
     * In the past, state was used to exclude items one by one (RemovedBoth was not listed, Removed* of invalidMask==0 was not listed),
     * So "do filter AB on a pair that already has remove both" will filter out the empty list or only the original pair will be left.
     * It is completely different from what was filtered out in the Pending state.
     */
    const FileEntry &other = m_files[otherIdx];
    return !other.inDuplicate && !other.currentPath.isEmpty();
}

void ImageDeduplicateWindow::swapPairSides(const std::shared_ptr<PairInfo> &p)
{
    /*
     * Swap the left and right sides of a pair. The caller must already hold p->stateMutex.
     *
     * You cannot just change idxA/idxB:RemovedA/InvalidA. These states are **relative to the current A/B**.
     * Just changing the subscript will cause "removed" to go to the other side. Therefore, the status, failure reason, and superposition bit are turned over together.
     */
    if (!p) return;

    std::swap(p->idxA, p->idxB);
    std::swap(p->invalidCauseForA, p->invalidCauseForB);
    flipStateSides(p->state, p->removedMask);   // See pairstate_math.h for rules
    /*
     * invalidMask should also be translated: it also records "A side/B side".
     * If you don't translate it, "B has been deleted by another pair" will become "A has been deleted" after swapping - the display and judgment are completely misaligned.
     */
    p->invalidMask = flipMaskSides(p->invalidMask);
}

bool ImageDeduplicateWindow::removeSideOfPair(const std::shared_ptr<PairInfo> &p, bool sideA,
                                             QVector<int> *changedRows)
{
    /*
     * Only remove one side, without the "restore the other side first" semantics of remove A/B.
     * The caller must already hold p->stateMutex.
     *
     * Why can't we use applyActionToPair:? It treats RemoveA as "change of mind"——
     * When prevState is RemovedB, B will be restored first. The anchor point has been deleted in the filter,
     * Going that way would mess up the "side to keep".
     */
    if (!p) return false;

    /*
     * Just like applyActionToPair, print the timestamp of "how many times the action was taken".
     *
     * The deletion (composite state) on the failed pair was not marked before seq, and is always 0 - in importdedupe
     * finalizePlan Press maxSeq to rule that "the same file has been decided differently by multiple pairs" will lose to any
     * If the action is correct, the user's last deletion will be discarded as an "earlier intention".
     */
    p->decisionSeq = ++m_decisionSeq;

    const int fileIdx = sideA ? p->idxA : p->idxB;
    if (fileIdx < 0 || fileIdx >= (int)m_files.size()) return false;
    if (m_files[fileIdx].currentPath.isEmpty()) return false;
    if (m_files[fileIdx].inDuplicate) return true;   // Already in duplicate, deemed completed

    if (!moveToDuplicate(fileIdx, p, /*optimistic=*/-1, /*rollback=*/-1))
        return false;

    // Other pairs referencing the same picture will be invalidated accordingly (same as ordinary remove)
    markRelatedPairsValidState(m_files[fileIdx], p, false, changedRows);

    /*
     * The state advancement is handed over to the pure function of pairstate_math.h:
     * Failed pair -> Keep Invalid* + record the overlay bit (otherwise, clicking it will not jump back to the offending pair);
     * Valid pairs -> converge to RemovedA/B/Both.
     */
    applyRemovalToState(p->state, p->removedMask, sideA);
    return true;
}

int ImageDeduplicateWindow::filterMemberPos(int pairIndex) const
{
    for (int i = 0; i < (int)m_filter.members.size(); ++i) {
        if (m_filter.members[i].pairIndex == pairIndex) return i;
    }
    return -1;
}

int ImageDeduplicateWindow::nextActionableMember(int fromPos, int step) const
{
    /*
     * There is only one thing to do in the filter: delete "other side". The anchor point is nailed after the A position, and that side is B.
     * So "can handle" == B side is still in place. Lines that have been deleted are skipped, otherwise the user will always
     * Go back and forth on the dead line.
     */
    if (step == 0) return -1;
    for (int i = fromPos + step; i >= 0 && i < (int)m_filter.members.size(); i += step) {
        const int pi = m_filter.members[i].pairIndex;
        if (pi < 0 || pi >= (int)m_pairs.size()) continue;
        const auto &p = m_pairs[pi];
        if (!p) continue;

        int idxB = -1;
        {
            std::lock_guard<std::mutex> lkState(p->stateMutex);
            idxB = p->idxB;
        }
        if (idxB < 0 || idxB >= (int)m_files.size()) continue;
        if (m_files[idxB].inDuplicate || m_files[idxB].currentPath.isEmpty()) continue;

        return i;
    }
    return -1;
}

void ImageDeduplicateWindow::startFilterFromCurrentPair(FilterEntryMode mode)
{
    /*
     * Entrance to Shift+A / Shift+S / Shift+D: Use the currently displayed pair as the anchor point to filter.
     *
     * **Deliberately not looking at the multiple selections in the list**: The anchor point for filtering is one picture (filter both is two pictures), and the entire list
     * will be reorganized into "pairs containing this image"; multiple selections have no meaning here, and are the same as remove A/B/both
     * The "do it once for each selected pair" is the opposite semantics. So the anchor point is always m_currentIndex.
     */
    int current = -1;
    {
        std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
        current = m_currentIndex;
    }
    if (current < 0 || current >= (int)m_pairs.size()) {
        createFloatingLabel(this, QStringLiteral("There are currently no image pairs to filter"));
        return;
    }

    /*
     * Screening cannot be done when the displayed image is not on the screen: the previous pair of images are still posted on the screen, and the user thinks that the image in front of them is being screened.
     * The actual anchor point is the pair that has not yet been displayed. (The same gate of remove A/B is in
     * In applyActionToCurrentPair / dispatchPairAction, you must block it yourself. )
     */
    if (m_pairActionButtonsLocked) {
        createFloatingLabel(this, QStringLiteral("The picture is not on the screen yet, wait until this pair is displayed and then filter"));
        return;
    }

    /* Already in the filter / directory direction undecided / Deferred mode: startSimilarityFilter will block it and give prompts */
    startSimilarityFilter(current, mode);
}

bool ImageDeduplicateWindow::startSimilarityFilter(int pairIndex, FilterEntryMode mode)
{
    if (m_filter.active) {
        createFloatingLabel(this, QStringLiteral("Already being filtered and cannot be nested"));
        logDetail(QStringLiteral("[%1] Ignore filtering request: Already in filtering state").arg(nowStr()));
        return false;
    }
    if (blockedByFolderDecision(QStringLiteral("Filter similar images")))
        return false;

    /*
     * Deferred (import sorting / remove cover) does not support filtering.
     *
     * The file operations in those two modes must wait until the window is closed and the session will generate a unified plan, and the plan is **according to pair status**
     * Pushed out (pathA is retained/moved into the B tree, pathB into the recycle bin...). It will appear in the filter
     * The superposition state of "invalid + removed": its "removed" is only recorded in removedMask,
     * The plan generator only recognizes RemovedA/B/Both, and the deletion will be silently discarded;
     * Hard translation into RemovedB will cause the plan to move a picture that has been processed by another pair.
     * Instead of giving a lying result, it's better to block it here.
     */
    if (m_fileOpMode == FileOpMode::Deferred) {
        createFloatingLabel(this, QStringLiteral("The current mode (import sorting/remove cover) does not support filtering"));
        logDetail(QStringLiteral("[%1] Refusal to filter: File operations in Deferred mode are uniformly executed by the plan after closing the window")
                    .arg(nowStr()), true);
        return false;
    }

    std::shared_lock<std::shared_mutex> lk(m_mutex);
    MMutexScope mScope(g_iwdMMutexDepth);
    std::lock_guard<std::mutex> lkIndex(currentIndexMutex);

    if (pairIndex < 0 || pairIndex >= (int)m_pairs.size())
        return false;
    std::shared_ptr<PairInfo> origin = m_pairs[pairIndex];
    if (!origin) return false;

    int anchorA = -1, anchorB = -1;
    {
        std::lock_guard<std::mutex> lkState(origin->stateMutex);
        anchorA = origin->idxA;
        anchorB = origin->idxB;
    }
    if (anchorA < 0 || anchorA >= (int)m_files.size()
        || anchorB < 0 || anchorB >= (int)m_files.size())
        return false;

    /* The action selected when entering the filter = the original action to be executed immediately */
    QVector<int> anchors;
    ActionRecord::Type originType = ActionRecord::RemoveBoth;
    switch (mode) {
    case FilterFromA:    anchors << anchorA;                originType = ActionRecord::RemoveA;    break;
    case FilterFromB:    anchors << anchorB;                originType = ActionRecord::RemoveB;    break;
    case FilterFromBoth: anchors << anchorA << anchorB;     originType = ActionRecord::RemoveBoth; break;
    }

    auto fileNameOf = [this](int idx) -> QString {
        return (idx >= 0 && idx < (int)m_files.size())
                   ? QFileInfo(m_files[idx].currentPath).fileName()
                   : QStringLiteral("?");
    };

    /*
     * ---- 1) Immediately move the action to the original pair ----
     *
     * This is the core of this change: the original pair is no longer "hanging Pending and then deleting it when exiting the filter".
     * If the user selects remove both and filter, first set this pair to removed both;
     * If you want to change your mind later, exit the filter and press a/d on the original pair. This is the ordinary "change your mind" semantics.
     * (RemoveA of applyActionToPair will restore the previously deleted B).
     *
     * As soon as the anchor point is removed, all sibling pairs "containing this picture" immediately become Invalid A/B - that is
     * The batch to be cleaned up is still alive on the other side.
     */
    {
        std::lock_guard<std::mutex> lkState(origin->stateMutex);
        applyActionToPair(origin, originType);
    }
    dedupenv::playSound(DedupSound::SingleAction);
    logDetail(QStringLiteral("[%1] Enter the filter: original pair pair %2 first execute %3(%4 ↔ %5)")
                .arg(nowStr()).arg(pairIndex)
                .arg(actionName(originType), fileNameOf(anchorA), fileNameOf(anchorB)), true);

    /*
     * ---- 2) Collect members ----
     *
     * "Member" = a pair that contains any anchor point other than the original pair and the other side is still alive.
     * The original pair is no longer in the list: it has been processed according to the user's choice, leaving a row in the list is just noise
     * (In the past, it was only read-only, and the user reported "there is always one pending and cannot be moved", which is it).
     */
    std::vector<FilterMember> members;
    int rejectedNoOther = 0;      // The anchor point is included but the other side is gone
    for (int i = 0; i < (int)m_pairs.size(); ++i) {
        if (i == pairIndex) continue;
        const std::shared_ptr<PairInfo> &p = m_pairs[i];
        if (!p) continue;

        /*
         * idxA/idxB and "Is the other side still there" must be viewed in the same lock:
         * swapPairSides will translate A/B on the spot. If you read it twice, you may misidentify the "anchor point" and "other side".
         */
        int anchorForThis = -1;
        bool usable = false;
        {
            std::lock_guard<std::mutex> lkState(p->stateMutex);
            for (int a : std::as_const(anchors)) {
                if (p->idxA == a || p->idxB == a) { anchorForThis = a; break; }
            }
            usable = (anchorForThis >= 0) && filterMemberUsable(p, anchorForThis);
        }
        if (anchorForThis < 0) continue;      // No anchor points
        if (!usable) {
            ++rejectedNoOther;
            continue;
        }

        FilterMember m;
        m.pairIndex = i;
        m.anchorFile = anchorForThis;
        members.push_back(m);
    }

    /*
     * ---- 3) No other members: do not enter the screening interface ----
     *
     * This pair is the entire "family" (other pairs containing anchor points have no other side to delete),
     * There is no point in entering a filtering interface that only has one item to process. Process the original pair directly according to the action selected by the user,
     * Just a reminder and move forward.
     */
    if (members.empty()) {
        finalizePairStateChange(DuplicatePairListView::ScrollNever);

        const int next = findNextPending(pairIndex);
        if (next >= 0 && next < (int)m_pairs.size())
            displayPairByIndex(next, m_dataEpoch);
        else
            showNoMorePairs();

        logDetail(QStringLiteral("[%1] The filter did not enter: there are no other similar pairs (the %2 pair contains anchor points but the other side has been deleted),"
                               "%4 has been executed directly on pair %3")
                    .arg(nowStr()).arg(rejectedNoOther).arg(pairIndex)
                    .arg(actionName(originType)), true);
        createFloatingLabel(this,
                            QStringLiteral("No other similar pairing: %1 has been executed directly, skip to the next pair")
                                .arg(actionName(originType)));
        return false;
    }

    /* ---- 4) Establish session ---- */
    m_filter = PairFilterSession();
    m_filter.active = true;
    m_filter.mode = mode;
    m_filter.anchorFiles = anchors;
    m_filter.originPair = origin;
    m_filter.originPairIndex = pairIndex;
    m_filter.members = members;

    /*
     * Pin the anchor point to position A. Original in-place swap at B bit, and noted it down -
     * You have to change back when exiting, otherwise the left and right sides of the pair in the list will be inexplicably reversed.
     */
    for (FilterMember &m : m_filter.members) {
        const std::shared_ptr<PairInfo> &p = m_pairs[m.pairIndex];
        if (!p) continue;
        std::lock_guard<std::mutex> lkState(p->stateMutex);
        if (p->idxB == m.anchorFile && p->idxA != m.anchorFile) {
            swapPairSides(p);
            m.swapped = true;
        }
    }

    rebuildPairList();
    updateFilterUi();

    QString anchorName = fileNameOf(anchors.value(0, -1));
    if (anchors.size() > 1)
        anchorName = QStringLiteral("%1 + %2").arg(anchorName, fileNameOf(anchors[1]));

    logLine(QStringLiteral("[%1] Filter: %4 similar to %2 (%3)")
                .arg(nowStr()).arg(anchorName, actionName(originType))
                .arg(m_filter.members.size()), true);
    createFloatingLabel(this, QStringLiteral("Filtered %1 pair (anchor executed %2): a/s remove B, d restores removed B, Tab exits")
                                  .arg(m_filter.members.size()).arg(actionName(originType)));

    /*
     * ===== Display switching must wait for the disk operation of the original pair to be completed =====
     *
     * Each row of members contains an anchor point, and the anchor point has just been removed: FileEntry has been optimistically changed to
     * <Original directory>/duplicate/xxx, but the real rename is still in the queue of the file operation thread.
     * If you switch to decoding at this moment, what you read in the background is a path that does not exist yet - if you fail once, you will
     * Mark this pair as "Picture cannot be displayed". What the user sees is a blank picture, but the file is actually fine.
     *
     * holdAdvanceUntilFileOpsSettle is a ready-made "wait for the disk to be placed before moving forward" mechanism: after landing
     * handleFileOpResult -> advanceToNextPendingIfOn will call findNextPending,
     * In the screening state, it happens to fall on the first member that can be processed. No one queued (the anchor point was already there
     * duplicate), it returns false, then switch immediately - the path on that road is always valid.
     */
    if (holdAdvanceUntilFileOpsSettle(origin)) {
        logDetail(QStringLiteral("[%1] Filter: The original pair of moves has been added to the team, wait until the order is placed and then switch to the first member")
                    .arg(nowStr()));
        return true;
    }

    /* Cursor: the first member that can still be processed (still on the other side) */
    int startPos = nextActionableMember(-1, +1);
    if (startPos < 0) startPos = 0;

    displayPairByIndex(m_filter.members[startPos].pairIndex, m_dataEpoch);
    return true;
}

bool ImageDeduplicateWindow::filterRemoveOtherSide(int pos, bool navigate)
{
    if (pos < 0 || pos >= (int)m_filter.members.size())
        return false;

    const int pairIndex = m_filter.members[pos].pairIndex;
    if (pairIndex < 0 || pairIndex >= (int)m_pairs.size())
        return false;
    std::shared_ptr<PairInfo> p = m_pairs[pairIndex];
    if (!p) return false;

    bool ok = false;
    {
        // After pinning, the "other side" must be at the B position
        std::lock_guard<std::mutex> lkState(p->stateMutex);

        const int idxB = p->idxB;
        if (idxB < 0 || idxB >= (int)m_files.size()
            || m_files[idxB].inDuplicate || m_files[idxB].currentPath.isEmpty()) {
            /*
             * The other side is no longer there: there is nothing to delete in this line (common in remove both filter
             * a-c / b-c are present at the same time. After deleting c, the other line will also disappear on that side).
             * Let me be clear, don't just silently assume "it's been deleted" and jump forward.
             */
            ok = false;
        } else {
            ok = removeSideOfPair(p, /*sideA=*/false);
        }
    }
    if (!ok) {
        createFloatingLabel(this, QStringLiteral("The other side of the pair is no longer there (no similar pictures to delete)"));
        logDetail(QStringLiteral("[%1] Filter: pair The other side of %2 is no longer there, skip")
                    .arg(nowStr()).arg(pairIndex));
        return false;
    }
    // Single pair processing in filtering: consistent with pop in the ordinary list (users can hear "this takes effect")
    dedupenv::playSound(DedupSound::SingleAction);

    // The number of members is small, and the subset list can be directly reconstructed: if the brother row is implicated as Invalid, it can be refreshed in one go.
    refreshFilterList();

    if (navigate) {
        const int next = nextActionableMember(pos, +1);
        if (next >= 0) {
            displayPairByIndex(m_filter.members[next].pairIndex, m_dataEpoch);
            updateFilterUi();
        } else {
            // Note: There is no automatic exit here (user request), just a prompt
            createFloatingLabel(this, QStringLiteral("There are no processing items left in the filter. Click finished to exit."));
        }
    }

    logDetail(QStringLiteral("[%1] Filter: pair %2 Remove the other side").arg(nowStr()).arg(pairIndex));
    return true;
}

bool ImageDeduplicateWindow::markPairSkippedUndoingOwnRemoval(const std::shared_ptr<PairInfo> &p)
{
    /*
     * "jump this pair" = I don't want to delete anything from this pair.
     *
     * So first move the deleted side of [this pair] back from duplicate (it does not affect the anchor point: the anchor point is another pair
     * If deleted, record it in invalidMask. When restoring, only recognize ownRemovalBits), and then mark the status as Skipped.
     *
     * Key_Skip in the previous filter only processed Pending: and remove B had no response to pressing the space.
     * You must first "Restore to Pending" and click again - this is what the user clearly reported.
     */
    if (!p) return false;

    const bool hasA = (p->idxA >= 0 && p->idxA < (int)m_files.size());
    const bool hasB = (p->idxB >= 0 && p->idxB < (int)m_files.size());

    std::lock_guard<std::mutex> lkState(p->stateMutex);

    const quint8 own = ownRemovalBits(p->state, p->removedMask);
    if (hasA && (own & SideBitA)) {
        const int idx = p->idxA;
        if (restoreFromDuplicate(idx, p))
            markRelatedPairsValidState(m_files[idx], p, true);
    }
    if (hasB && (own & SideBitB)) {
        const int idx = p->idxB;
        if (restoreFromDuplicate(idx, p))
            markRelatedPairsValidState(m_files[idx], p, true);
    }

    /*
     * removedMask Clear: This pair no longer deletes anyone.
     * state is fixed to Skipped - even if there is another side deleted in invalidMask,
     * That thing is expressed by invalidMask (listed as "Skipped + InvalidA/B"),
     * There is no need (and should not) be translated into Invalid*: the user means "skip this pair".
     */
    p->removedMask = 0;
    p->state = PairState::Skipped;
    p->decisionSeq = ++m_decisionSeq;
    return true;
}

bool ImageDeduplicateWindow::filterSkipMember(int pos, bool navigate)
{
    if (pos < 0 || pos >= (int)m_filter.members.size())
        return false;

    const int pairIndex = m_filter.members[pos].pairIndex;
    if (pairIndex < 0 || pairIndex >= (int)m_pairs.size())
        return false;
    std::shared_ptr<PairInfo> p = m_pairs[pairIndex];
    if (!p) return false;

    if (!markPairSkippedUndoingOwnRemoval(p)) {
        createFloatingLabel(this, QStringLiteral("Skip failure (see log)"));
        logDetail(QStringLiteral("[%1] Filter: pair %2 Skip failed").arg(nowStr()).arg(pairIndex), true, 3);
        return false;
    }
    dedupenv::playSound(DedupSound::SingleAction);

    refreshFilterList();

    if (navigate) {
        const int next = nextActionableMember(pos, +1);
        if (next >= 0) {
            displayPairByIndex(m_filter.members[next].pairIndex, m_dataEpoch);
            updateFilterUi();
        } else {
            createFloatingLabel(this, QStringLiteral("There are no processing items left in the filter. Click finished to exit."));
        }
    }

    logDetail(QStringLiteral("[%1] Filter: pair %2 Skip (the deleted side of this pair has been cancelled)")
                .arg(nowStr()).arg(pairIndex));
    return true;
}

void ImageDeduplicateWindow::filterApplyAction(ActionRecord::Type type)
{
    if (!m_filter.active) return;

    const int current = m_currentIndex;
    if (filterMemberPos(current) < 0) {
        createFloatingLabel(this, QStringLiteral("The current pair is not in the filtered set"));
        return;
    }
    /*
     * Unified sinking to the implementation of "only for a certain row": buttons/shortcut keys and right keys use the same set of semantics.
     * In order to prevent the two roads from giving different answers to "What does remove both mean in the screening".
     * navigate=true: automatically advances to the next line that can be processed after processing.
     */
    filterPairAction(current, type);
}

void ImageDeduplicateWindow::filterPairAction(int pairIndex, ActionRecord::Type type)
{
    if (!m_filter.active) return;
    if (blockedByFolderDecision(QStringLiteral("filter action"))) return;

    const int pos = filterMemberPos(pairIndex);
    if (pos < 0) {
        createFloatingLabel(this, QStringLiteral("This pair is not in the filtered set"));
        return;
    }

    const bool navigate = (pairIndex == m_currentIndex);

    /*
     * RemoveB / RemoveBoth is the same thing in the filter: the anchor point has been deleted when entering the filter,
     * The only thing that can be deleted in this line is the "other side" (pinned at position B).
     * Both items in the menu remain (the same as a normal list), but the semantics are no longer bifurcated.
     */
    if (type == ActionRecord::RemoveB || type == ActionRecord::RemoveBoth) {
        filterRemoveOtherSide(pos, navigate);
        return;
    }
    if (type == ActionRecord::Skip) {
        filterSkipMember(pos, navigate);
        return;
    }
    if (type == ActionRecord::RemoveA) {
        /*
         * Remove A is equivalent to "delete anchor point" in filtering: it has been processed according to the user's choice when entering.
         * To change your mind (for example, change from remove both to remove A), finished will be on the original pair after exiting
         * Just press d - RemoveA of applyActionToPair will automatically restore B.
         */
        createFloatingLabel(this, QStringLiteral("The anchor point has been processed according to the selection when entering; if you want to change your mind, please finished and change the original pair after exiting."));
        return;
    }
    if (type != ActionRecord::None)
        return;

    /* ----Restore to Pending ---- */
    std::shared_ptr<PairInfo> p;
    {
        if (pairIndex < 0 || pairIndex >= (int)m_pairs.size()) return;
        p = m_pairs[pairIndex];
    }
    if (!p) return;

    /* restorePairToPending Take stateMutex internally. You cannot lock it here first. */
    if (!restorePairToPending(p)) {
        createFloatingLabel(this, QStringLiteral("Recovery failed: The picture of this pair was moved by another pair."
                                                "Please go to the pair that caused the accident and make corrections."));
        return;
    }

    /*
     * After recovery this line may become "processable" again (the other side comes back),
     * It may also be because the anchor point has been deleted and no longer belongs to the filtered collection - it is easiest to rebuild the entire table.
     */
    refreshFilterList();
    updateFilterUi();
    if (navigate) {
        const int again = filterMemberPos(pairIndex);
        const int next = nextActionableMember(again, +1);
        if (next >= 0)
            displayPairByIndex(m_filter.members[next].pairIndex, m_dataEpoch);
    }
    logDetail(QStringLiteral("[%1] Filter: pair %2 Revert to Pending").arg(nowStr()).arg(pairIndex));
}

void ImageDeduplicateWindow::filterRestoreRemovedB()
{
    /*
     * D key in filter state: undo "remove B" (delete the other side) on the current row.
     *
     * The anchor point is deleted when entering the filter; the only action a member
     * row can have performed is deleting its B side (a/s). Pressing D brings that B
     * picture back from duplicate and returns the row to "can be processed" -
     * the filter itself stays active. Exiting is Tab / the finished button.
     */
    if (!m_filter.active) return;
    if (blockedByFolderDecision(QStringLiteral("Filter restore B"))) return;
    if (m_pairActionButtonsLocked) {
        createFloatingLabel(this, QStringLiteral("The picture is not on the screen yet, please wait until the pair is displayed before proceeding."));
        return;
    }

    std::shared_lock<std::shared_mutex> lk(m_mutex);
    MMutexScope mScope(g_iwdMMutexDepth);
    std::lock_guard<std::mutex> lkIndex(currentIndexMutex);

    if (m_currentIndex < 0 || m_currentIndex >= (int)m_pairs.size()) return;
    const int pos = filterMemberPos(m_currentIndex);
    if (pos < 0) {
        createFloatingLabel(this, QStringLiteral("The current pair is not in the filtered set"));
        return;
    }
    const int pairIndex = m_currentIndex;
    std::shared_ptr<PairInfo> p = m_pairs[pairIndex];
    if (!p) return;

    bool ownRemovedB = false;
    {
        std::lock_guard<std::mutex> lkState(p->stateMutex);
        ownRemovedB = (ownRemovalBits(p->state, p->removedMask) & SideBitB) != 0;
    }
    if (!ownRemovedB) {
        // Nothing was deleted by this row (e.g. an unprocessed member): nothing to restore.
        createFloatingLabel(this, QStringLiteral("The other side of this pair has not been removed; nothing to restore"));
        logDetail(QStringLiteral("[%1] Filter: pair %2 has no removed B to restore").arg(nowStr()).arg(pairIndex));
        return;
    }

    /* Restore only this pair's own B side (same path as Revert to Pending) */
    if (!restorePairToPending(p)) {
        createFloatingLabel(this, QStringLiteral("Restore B failed (see log)"));
        logDetail(QStringLiteral("[%1] Filter: pair %2 restore B failed").arg(nowStr()).arg(pairIndex), true, 3);
        return;
    }

    refreshFilterList();
    updateFilterUi();
    // Stay on the restored row and refresh the big pictures (B is back on disk/in place).
    displayPairByIndex(pairIndex, m_dataEpoch, DuplicatePairListView::ScrollNever);
    createFloatingLabel(this, QStringLiteral("Restored the removed B side"));
    logDetail(QStringLiteral("[%1] Filter: pair %2 restore removed B side").arg(nowStr()).arg(pairIndex));
}

/*
 * Batch actions in filtering state (Ctrl+A select all -> a/s/ space, or box select multiple lines -> right click).
 *
 * The same set of rules as single-line paths, except:
 * · Targets that are not in the filtered set are skipped directly (batch selection may span outside the set);
 * · There will be no floating prompt in case of failure (dozens of lines played at the same time will obscure the screen), and only the cumulative number will be written in the log;
 * · The list is only reconstructed once at the end - refreshFilterList is the entire table reconstruction,
 * Calling the session line by line for 35,000 pairs is dozens of O(N).
 */
void ImageDeduplicateWindow::filterBatchAction(const QVector<int> &pairIndices,
                                              ActionRecord::Type type)
{
    if (!m_filter.active) return;
    if (blockedByFolderDecision(QStringLiteral("Filter batch operations"))) return;

    if (type != ActionRecord::None && type != ActionRecord::RemoveB
        && type != ActionRecord::RemoveBoth && type != ActionRecord::Skip) {
        createFloatingLabel(this, QStringLiteral("In the filter, only the paired side of a removed row can be removed, skipped, or restored to Pending."));
        logDetail(QStringLiteral("[%1] Filter batch: ignore unsupported actions %2")
                    .arg(nowStr()).arg(int(type)), true);
        return;
    }

    QVector<int> ordered = pairIndices;
    std::sort(ordered.begin(), ordered.end());
    ordered.erase(std::unique(ordered.begin(), ordered.end()), ordered.end());

    /*
     * The batch path does not have its own lock like applyActionToCurrentPair: here the standard lock order is followed
     * (m_mutex shared -> currentIndexMutex) Get it yourself and register MMutexScope in the entire section.
     * If the lock is not taken, restorePairToPending / markRelatedPairsValidState will traverse while
     * m_pairs was modified by a background thread (all "should be externally locked" in the comments mean this).
     * The displayPairByIndex at the end relies on MMutexScope so that shared locks are not added repeatedly.
     */
    std::shared_lock<std::shared_mutex> lk(m_mutex);
    MMutexScope mScope(g_iwdMMutexDepth);
    std::lock_guard<std::mutex> lkIndex(currentIndexMutex);

    int applied = 0;
    int skipped = 0;
    for (int pairIndex : std::as_const(ordered)) {
        if (pairIndex < 0 || pairIndex >= (int)m_pairs.size()) { ++skipped; continue; }
        if (filterMemberPos(pairIndex) < 0) { ++skipped; continue; }   // Not in the filtered set

        std::shared_ptr<PairInfo> p = m_pairs[pairIndex];
        if (!p) { ++skipped; continue; }

        if (type == ActionRecord::None) {
            /*
             * Recovery no longer always rejects invalid pairs: restorePairToPending Now only the deleted pictures of [this pair] will be undoed.
             * When none of the pairs are deleted (pure failure), it will return false - just leave it to it to judge.
             */
            if (restorePairToPending(p)) ++applied;
            else                         ++skipped;
            continue;
        }

        if (type == ActionRecord::Skip) {
            /*
             * Skip: Undo the deleted side + mark Skipped.
             * In the past, Skip was directly rejected here (the reason was "overlapping with filtering semantics"), so the user wanted to
             * "Change this deleted pair to jumped" can only restore Pending one by one first - has been repaired.
             */
            if (markPairSkippedUndoingOwnRemoval(p)) ++applied;
            else                                     ++skipped;
            continue;
        }

        /* RemoveB / RemoveBoth: delete the "other side" (it must be in the B position after pinning) */
        bool ok = false;
        {
            std::lock_guard<std::mutex> lkState(p->stateMutex);
            const int idxB = p->idxB;
            if (idxB < 0 || idxB >= (int)m_files.size()
                || m_files[idxB].inDuplicate || m_files[idxB].currentPath.isEmpty()) {
                ok = false;                        // The other side is gone
            } else {
                ok = removeSideOfPair(p, /*sideA=*/false);
            }
        }
        if (ok) ++applied;
        else    ++skipped;
    }

    if (applied > 0)
        dedupenv::playSound(DedupSound::BatchAction);

    refreshFilterList();
    updateFilterUi();

    logLine(QStringLiteral("[%1] Filter batch (%2): %3/%4 processed, %5 skipped")
                .arg(nowStr(), actionName(type)).arg(applied).arg(ordered.size()).arg(skipped), true);

    /*
     * If the currently displayed pair is no longer available/cannot be processed, go to the next processable item;
     * If not, just stay put (the filtering will not exit automatically, consistent with the caliber of nextActionableMember).
     */
    const int pos = filterMemberPos(m_currentIndex);
    if (pos < 0) {
        const int next = nextActionableMember(-1, +1);
        if (next >= 0) {
            displayPairByIndex(m_filter.members[next].pairIndex, m_dataEpoch);
            updateFilterUi();
        }
    } else if (nextActionableMember(pos - 1, +1) != pos) {
        /* The current line can no longer be processed by itself: don’t leave a pair of “nothing to delete” images on the screen */
        const int next = nextActionableMember(pos, +1);
        if (next >= 0) {
            displayPairByIndex(m_filter.members[next].pairIndex, m_dataEpoch);
            updateFilterUi();
        }
    }
}

void ImageDeduplicateWindow::refreshFilterList()
{
    rebuildPairList();
    syncPairListSelectionNoLock(DuplicatePairListView::ScrollNever);
}

void ImageDeduplicateWindow::updateFilterUi()
{
    // The right-click menu of the list depends on it to decide "which items to put" (only remove B/both is left in the filtered state)
    if (m_pairList) {
        m_pairList->setFilterMode(m_filter.active);
        m_pairList->setFilterAvailable(m_fileOpMode != FileOpMode::Deferred);
    }

    if (!ui.btn_rm_a) return;

    if (!m_filter.active) {
        ui.btn_rm_a->setText(QStringLiteral("remove A"));
        if (ui.btn_rm_b)    ui.btn_rm_b->setEnabled(true);
        if (ui.btn_rm_both) ui.btn_rm_both->setEnabled(true);
        return;
    }

    ui.btn_rm_a->setText(QStringLiteral("finished"));

    /*
     * Title: The filter pattern must be visible at a glance, otherwise the user will think that there are only a few pairs left in the entire list.
     * The remaining quantity is calculated as "B side is still there", which is consistent with the caliber of nextActionableMember.
     */
    int left = 0;
    for (const FilterMember &m : m_filter.members) {
        const int pi = m.pairIndex;
        if (pi < 0 || pi >= (int)m_pairs.size()) continue;
        const auto &p = m_pairs[pi];
        if (!p) continue;
        int idxB = -1;
        {
            std::lock_guard<std::mutex> lkState(p->stateMutex);
            idxB = p->idxB;
        }
        if (idxB >= 0 && idxB < (int)m_files.size()
            && !m_files[idxB].inDuplicate && !m_files[idxB].currentPath.isEmpty())
            ++left;
    }

    QString anchorName = QStringLiteral("?");
    const int firstAnchor = m_filter.anchorFiles.value(0, -1);
    if (firstAnchor >= 0 && firstAnchor < (int)m_files.size())
        anchorName = QFileInfo(m_files[firstAnchor].currentPath).fileName();
    if (m_filter.anchorFiles.size() > 1) {
        const int second = m_filter.anchorFiles[1];
        if (second >= 0 && second < (int)m_files.size()) {
            anchorName += QStringLiteral(" + ")
                          + QFileInfo(m_files[second].currentPath).fileName();
        }
    }
    setWindowTitle(QStringLiteral("FILTER %1  —  %2/%3 left  (Tab / finished to exit)")
                       .arg(anchorName).arg(left).arg(m_filter.members.size()));
}

void ImageDeduplicateWindow::finishSimilarityFilter()
{
    if (!m_filter.active) return;

    std::shared_lock<std::shared_mutex> lk(m_mutex);
    MMutexScope mScope(g_iwdMMutexDepth);
    std::lock_guard<std::mutex> lkIndex(currentIndexMutex);

    /*
     * The file action is completed the moment it enters the filter (the original pair is processed according to the action selected by the user, and the member deletes the other side as needed).
     * When exiting, only accounting is left: change A/B back, reset the session, return to the original pair or the next pending pair.
     */
    int leftToDo = 0;
    for (const FilterMember &m : m_filter.members) {
        if (m.pairIndex < 0 || m.pairIndex >= (int)m_pairs.size()) continue;
        const auto &p = m_pairs[m.pairIndex];
        if (!p) continue;
        int otherIdx = -1;
        {
            std::lock_guard<std::mutex> lkState(p->stateMutex);
            otherIdx = (p->idxA == m.anchorFile) ? p->idxB : p->idxA;
        }
        if (otherIdx >= 0 && otherIdx < (int)m_files.size()
            && !m_files[otherIdx].inDuplicate && !m_files[otherIdx].currentPath.isEmpty()) {
            ++leftToDo;
        }
    }

    /* ---- 1) A/B Exchange back ---- */
    for (auto it = m_filter.members.rbegin(); it != m_filter.members.rend(); ++it) {
        if (!it->swapped) continue;
        if (it->pairIndex < 0 || it->pairIndex >= (int)m_pairs.size()) continue;
        const std::shared_ptr<PairInfo> &p = m_pairs[it->pairIndex];
        if (!p) continue;
        std::lock_guard<std::mutex> lkState(p->stateMutex);
        /* Only change it back when the anchor point is indeed still at the A position (otherwise it means that this pair has been moved by other paths) */
        if (p->idxA != it->anchorFile) continue;
        swapPairSides(p);
    }

    /* ---- 2) Reset session ---- */
    const int originIndex = m_filter.originPairIndex;
    const std::shared_ptr<PairInfo> originPair = m_filter.originPair;
    /* Write down the way you came in, and write clearly in the exit log "what kind of screening" this round is (very important during troubleshooting) */
    const ActionRecord::Type originType =
        (m_filter.mode == FilterFromA) ? ActionRecord::RemoveA
        : (m_filter.mode == FilterFromB ? ActionRecord::RemoveB
                                        : ActionRecord::RemoveBoth);

    m_filter = PairFilterSession();
    updateFilterUi();
    rebuildPairList();

    /* ---- 3) Drop point: original pair (may be changed back to Pending) or the next Pending after it ---- */
    int target = -1;
    if (originIndex >= 0 && originIndex < (int)m_pairs.size()
        && m_pairs[originIndex] == originPair) {
        std::lock_guard<std::mutex> lkState(originPair->stateMutex);
        if (originPair->state == PairState::Pending)
            target = originIndex;
    }
    if (target < 0) {
        for (int i = qMax(0, originIndex); i < (int)m_pairs.size(); ++i) {
            std::lock_guard<std::mutex> lkState(m_pairs[i]->stateMutex);
            if (m_pairs[i]->state == PairState::Pending) { target = i; break; }
        }
    }
    if (target < 0)
        target = findNextPending();

    if (target >= 0 && target < (int)m_pairs.size())
        displayPairByIndex(target, m_dataEpoch);
    else
        showNoMorePairs();

    logDetail(QStringLiteral("[%1] Exit filtering (%2): Return to pair %3, there are still unprocessed pairs of %4 in the filtering")
                .arg(nowStr(), actionName(originType))
                .arg(target).arg(leftToDo), true);
    logLine(QStringLiteral("[%1] Filter finished: %2 pair(s) left unhandled").arg(nowStr()).arg(leftToDo));
    createFloatingLabel(this, QStringLiteral("Exited from filtering"));
}

/* ==========================================================================
 * Half selection internal: directory level "collection priority" determination
 * ========================================================================== */

QString ImageDeduplicateWindow::topDirPathOfFile(int fileIdx) const
{
    if (fileIdx < 0 || fileIdx >= (int)m_files.size())
        return QString();
    const FileEntry &fe = m_files[fileIdx];
    const QString sub = dedup::topLevelSubDirOf(fe.rootInputFolder, fe.currentPath);
    if (sub.isEmpty())
        return QString();   // Files placed directly under the input directory do not belong to any top-level subdirectory
    return QDir::cleanPath(fe.rootInputFolder + QLatin1Char('/') + sub).toLower();
}

QString ImageDeduplicateWindow::parentDirPathOfFile(int fileIdx) const
{
    /*
     * Immediate parent directory (lowercase normalized). It turns out that this set of writing methods is scattered in jumpForPair / filter /
     * In goToNextFolderRegionPair and lambda, after the sorting grouping key is changed to the direct parent directory
     * Collapsed into one - the evaluations everywhere must always be consistent, otherwise the "sorted clustered area" and
     * "Jump recognition area" is not correct.
     */
    if (fileIdx < 0 || fileIdx >= (int)m_files.size())
        return QString();
    const QString p = m_files[fileIdx].currentPath;
    if (p.isEmpty())
        return QString();
    return QDir::cleanPath(QFileInfo(p).absolutePath()).toLower();
}

bool ImageDeduplicateWindow::preferFileAsA(int ia, int ib) const
{
    if (ia < 0 || ia >= (int)m_files.size() || ib < 0 || ib >= (int)m_files.size())
        return ia <= ib;

    const FileEntry &A = m_files[ia];
    const FileEntry &B = m_files[ib];

    // 1) Directory-level package quality: The same set of works should be kept in a directory with higher quality
    const QString dirA = topDirPathOfFile(ia);
    const QString dirB = topDirPathOfFile(ib);
    if (!dirA.isEmpty() && !dirB.isEmpty() && dirA != dirB) {
        const int sa = m_dirScore.value(dirA, 0);
        const int sb = m_dirScore.value(dirB, 0);
        if (sa != sb) return sa > sb;
    }

    // 2) Single sheet indicator
    if (A.quality != B.quality) return A.quality > B.quality;
    if (A.filesize != B.filesize) return A.filesize > B.filesize;

    const qint64 pa = qint64(A.size.width()) * A.size.height();
    const qint64 pb = qint64(B.size.width()) * B.size.height();
    if (pa != pb) return pa > pb;

    // 3) Path depth, number of recursive pictures in the directory to which it belongs
    const int da = A.currentPath.count(QLatin1Char('/'));
    const int db = B.currentPath.count(QLatin1Char('/'));
    if (da != db) return da > db;      // Place A on the deeper side

    const int ca = m_dirImageCount.value(dirA);
    const int cb = m_dirImageCount.value(dirB);
    if (ca != cb) return ca > cb;      // The side with more pictures in the catalog is placed A

    return ia < ib;                    // Stable bottom line
}

QString ImageDeduplicateWindow::pairDirSortKey(int fileIdxA, int fileIdxB) const
{
    /*
     * Grouping granularity = A, B's respective **immediate parent directories**.
     * D/fa/sub1 ↔ D/fb/sub1 and D/fa/sub2 ↔ D/fb/sub1 are thus divided into two groups,
     * "Next directory comparison area" can be reached by jumping in one step; the collection direction (m_folderKeep) is still
     * The granularity of the top-level subdirectory is determined by folderKeepDirFor independently by topDir and does not affect each other.
     */
    return foldercompare::folderPairSortKey(parentDirPathOfFile(fileIdxA),
                                            parentDirPathOfFile(fileIdxB));
}

QHash<QString, foldergroup::Stat> ImageDeduplicateWindow::folderGroupStats() const
{
    QHash<QString, foldergroup::Stat> out;
    if (m_pairs.empty() || m_files.empty())
        return out;

    foldergroup::Thresholds th;
    th.pHash = m_pHashThreshold;
    th.dHash = m_dHashThreshold;
    th.orb   = m_orbMinInlierRatio;

    /*
     * First click "Directory Pair" to save the original records. The grouping key is the same normalization as dirKey used for sorting
     * (Granularity = A, B's respective direct parent directories, consistent with pairDirSortKey),
     * The bucketing itself (which picture belongs to which side and who is the reference side) is in foldergroup::summarizeDirPair,
     * It is a pure function with a single test - it is only responsible for getting the number from the window state.
     */
    QHash<QString, QVector<foldergroup::RawPair>> grouped;
    QHash<QString, QString> keepOf;   // Directory key -> Collection side directory
    grouped.reserve(int(m_pairs.size() / 4) + 8);
    keepOf.reserve(int(m_pairs.size() / 8) + 8);

    for (const std::shared_ptr<PairInfo> &p : m_pairs) {
        if (!p) continue;

        int ia = -1, ib = -1, ph = 0, dh = 0;
        double orb = 0.0;
        {
            std::lock_guard<std::mutex> lkState(p->stateMutex);
            ia = p->idxA;
            ib = p->idxB;
            ph = p->pHashDistance;
            dh = p->dHashDistance;
            orb = p->orbMatchRatio;
        }

        const QString da = parentDirPathOfFile(ia);
        const QString db = parentDirPathOfFile(ib);
        if (da.isEmpty() || db.isEmpty() || da == db)
            continue;   // Pairs in the same direct directory (or the path cannot be obtained) do not participate in inter-group sorting

        const QString key = foldercompare::folderPairSortKey(da, db);
        if (key.isEmpty())
            continue;

        grouped[key].push_back(foldergroup::RawPair{da, db, ia, ib, ph, dh, orb});
        if (!keepOf.contains(key)) {
            /*
             * m_folderKeep is the **top-level subdirectory** granularity (FolderCompare is the top-level directory),
             * The group's side directory is now the direct parent directory - summarizeDirPair is the
             * keepDir == Group side directory To determine the direction, the top-level granularity keep must be dropped to
             * On the specific side of this group: which direct parent directory is under the keep directory, that side is the collection side.
             * Two direct parent directories in the same subdivision group must belong to two different top-level subdirectories.
             * (If it is the same as the top layer, dirPairKeyOf is an empty string, and there will be no keep at all), and it will not hit both sides.
             */
            const QString keepTop = folderKeepDirFor(ia, ib);
            if (!keepTop.isEmpty()) {
                const QString keepPrefix = keepTop + QLatin1Char('/');
                const QString pa = parentDirPathOfFile(ia);
                const QString pb = parentDirPathOfFile(ib);
                if (pa == keepTop || pa.startsWith(keepPrefix))
                    keepOf.insert(key, pa);
                else if (pb == keepTop || pb.startsWith(keepPrefix))
                    keepOf.insert(key, pb);
            }
        }
    }

    out.reserve(grouped.size());
    for (auto it = grouped.constBegin(); it != grouped.constEnd(); ++it) {
        out.insert(it.key(),
                   foldergroup::summarizeDirPair(it.value(), keepOf.value(it.key()), th));
    }
    return out;
}

QSet<QString> ImageDeduplicateWindow::jumpedFolderPairKeys() const
{
    QSet<QString> keys;
    for (int i : m_folderManualSkipped) {
        if (i < 0 || i >= m_folderManualDirs.size()) continue;
        const QString k = dirPairKeyOf(m_folderManualDirs[i].first,
                                       m_folderManualDirs[i].second);
        if (!k.isEmpty())
            keys.insert(k);
    }
    return keys;
}

int ImageDeduplicateWindow::dropPairsBetweenJumpedFolders()
{
    const QSet<QString> jumped = jumpedFolderPairKeys();
    if (jumped.isEmpty() || m_pairs.empty())
        return 0;

    /*
     * Make a note of the currently displayed pair: it might just fall into the eliminated group.
     * Directly erase and then m_currentIndex will point to the "next pair" or cross the boundary, the next time
     * sortPairsFromIndex Press shared_ptr to search for curPair but cannot find it (it is no longer in the table),
     * So m_currentIndex will retain an offset value.
     */
    std::shared_ptr<PairInfo> curPair;
    if (m_currentIndex >= 0 && m_currentIndex < (int)m_pairs.size())
        curPair = m_pairs[m_currentIndex];

    const size_t before = m_pairs.size();
    m_pairs.erase(std::remove_if(m_pairs.begin(), m_pairs.end(),
                                 [this, &jumped](const std::shared_ptr<PairInfo> &p) {
                                     if (!p) return true;
                                     int ia = -1, ib = -1;
                                     {
                                         std::lock_guard<std::mutex> lkState(p->stateMutex);
                                         ia = p->idxA;
                                         ib = p->idxB;
                                     }
                                     return folderscope::isJumpedPair(
                                         jumped, topDirPathOfFile(ia), topDirPathOfFile(ib));
                                 }),
                   m_pairs.end());

    const int dropped = int(before - m_pairs.size());
    if (dropped <= 0)
        return 0;

    const bool curStillThere = curPair
        && std::find(m_pairs.begin(), m_pairs.end(), curPair) != m_pairs.end();
    if (!curStillThere) {
        std::lock_guard<std::mutex> lkIndex(currentIndexMutex);
        /*
         * The current pair has just been deleted (it belongs between the two directories jump),
         * Only the header can be returned - this is the only situation where "the position must be changed".
         */
        m_currentIndex = 0;
    }
    return dropped;
}

void ImageDeduplicateWindow::startPixelDiffPhaseForFolderMode(int epoch)
{
    /*
     * The special thing about half-selected internal: pair is built after FolderCompareWidget
     * (A/B cannot be placed before the directory direction is determined, otherwise everything the user selects will be in vain), so pix diff
     * Not even one pair was counted during the scanning phase.
     *
     * This means that "after calculating pix diff and then rearranging the whole" is the first and only time in half-selection mode
     * Opportunity to refine sorting by similarity: the first position of the sorting key is the directory pair, and the rearrangement will only be adjusted within the group.
     * It will not disrupt the grouping that the user has already started processing.
     *
     * Put it in the background thread like a normal path to avoid dozens of pairs of 32MP pictures from blocking UI.
     */
    if (!isFolderCompareMode() || m_pixDiffPhaseStarted)
        return;
    m_pixDiffPhaseStarted = true;

    m_pixDiffDoneCount.store(0);
    m_pixDiffExpectedCount.store(0);
    setProgressPhasePixelDiff();

    QPointer<ImageDeduplicateWindow> self(this);
    std::thread([self, epoch]() {
        if (!self) return;
        try {
            self->computeAllPixelDiffsAndResort(epoch);
        } catch (const std::exception &e) {
            recordTaskException("computeAllPixelDiffsAndResort(folder)", e.what());
        } catch (...) {
            recordTaskException("computeAllPixelDiffsAndResort(folder)", "non-std exception");
        }
    }).detach();
}

QString ImageDeduplicateWindow::folderKeepDirFor(int fileIdxA, int fileIdxB) const
{
    if (m_folderKeep.isEmpty())
        return QString();

    const QString da = topDirPathOfFile(fileIdxA);
    const QString db = topDirPathOfFile(fileIdxB);
    const QString key = dirPairKeyOf(da, db);
    if (key.isEmpty())
        return QString();
    return m_folderKeep.value(key);
}

void ImageDeduplicateWindow::recordFolderDecision(const QString &dirKeep, const QString &dirSub)
{
    if (dirKeep.isEmpty() || dirSub.isEmpty())
        return;

    const QString keep = QDir::cleanPath(dirKeep).toLower();
    const QString key = dirPairKeyOf(keep, QDir::cleanPath(dirSub).toLower());
    if (key.isEmpty())
        return;

    m_folderKeep.insert(key, keep);
}

void ImageDeduplicateWindow::clearFolderDecision(const QString &dirA, const QString &dirB)
{
    const QString key = dirPairKeyOf(QDir::cleanPath(dirA).toLower(),
                                     QDir::cleanPath(dirB).toLower());
    if (key.isEmpty())
        return;
    if (m_folderKeep.remove(key))
        logDetail(QStringLiteral("[%1] Directory direction withdrawn: %2 vs %3")
                    .arg(nowStr(), QFileInfo(dirA).fileName(), QFileInfo(dirB).fileName()));
}

void ImageDeduplicateWindow::analyzeInternalFolders()
{
    m_folderKeep.clear();
    m_folderManualViews.clear();
    m_folderManualDirs.clear();
    m_folderManualSkipped.clear();
    m_folderManualIndex = 0;

    // Only the input directory with half check (AcrossTopDirs) can be judged as a collection.
    QStringList roots;
    for (const FileEntry &fe : std::as_const(m_files)) {
        if (fe.internalMode != static_cast<int>(InternalDedup::AcrossTopDirs)) continue;
        if (!roots.contains(fe.rootInputFolder))
            roots << fe.rootInputFolder;
    }
    if (roots.isEmpty()) {
        logDetail(QStringLiteral("[%1] Directory-level collection judgment: If there is no input directory with half check (cb_internal half check), skip it")
                    .arg(nowStr()));
        return;
    }
    logDetail(QStringLiteral("[%1] Directory-level collection determination: %2 half-checked input directory")
                .arg(nowStr()).arg(roots.size()));

    const QStringList exts = dedup::supportedExtensions();
    int cmpCount = 0;

    /*
     * ORB Session-level cache of match rates.
     * Each pair of directories in analyze() must be run twice for greedy matching (n*m similarity scores), and the same pair of images will be
     * Asked repeatedly; while verifyOrbPair is a complete BFMatcher::knnMatch + RANSAC every time.
     * When there are many directories and pictures, not caching here is a waste - the prompt §8 clearly requires "do not count the same feature twice".
     * key = Two file subscripts (unordered) packed into 64 bits, so each pair of images in a scan is counted once at most.
     */
    QHash<quint64, foldercompare::OrbMatch> orbCache;
    int orbComputed = 0, orbRequested = 0;

    QVector<foldercompare::ImageItem> items;
    QVector<int> fileIdxOfItem;

    for (int i = 0; i < (int)m_files.size(); ++i) {
        const FileEntry &fe = m_files[i];
        // Only half-checked input directories participate (other input directories follow their respective internal rules)
        if (fe.internalMode != static_cast<int>(InternalDedup::AcrossTopDirs)) continue;

        // Only pictures are allowed to participate (resource files such as PSD/ZIP/GIF/MP4 do not enter the directory similarity statistics)
        const QString sfx = QFileInfo(fe.currentPath).suffix().toLower();
        if (!exts.contains(sfx)) continue;

        foldercompare::ImageItem it;
        it.path = fe.currentPath;
        it.quality = fe.quality;
        it.filesize = fe.filesize;
        it.width = fe.size.width();
        it.height = fe.size.height();
        it.pHash = fe.pHash;
        it.dHash = fe.dHash;
        it.sha = QByteArray(fe.SHA256, sizeof(fe.SHA256));
        // The second piece of evidence that the shared descriptor fingerprint = "Worth counting ORB" is that the hash is no longer a one-vote veto.
        it.orbFingerprints = dedup::orbFingerprintKeys(fe.orbDescriptors);

        items << it;
        fileIdxOfItem << i;
    }
    if (items.size() < 2) {
        logDetail(QStringLiteral("[%1] Directory-level collection judgment: less than 2 pictures participate in the comparison, skip").arg(nowStr()));
        return;
    }

    foldercompare::Options opt;
    opt.pHashThreshold = m_pHashThreshold;
    opt.dHashThreshold = m_dHashThreshold;
    opt.orbMinInliers  = m_orbMinInliers;    // Exactly the same as buildPairsFromFiles
    opt.orbMinRatio    = m_orbMinInlierRatio;
    opt.orbMatch = [this, fileIdxOfItem, &orbCache, &orbComputed, &orbRequested]
                   (int a, int b) -> foldercompare::OrbMatch {
        const int fa = fileIdxOfItem.value(a, -1);
        const int fb = fileIdxOfItem.value(b, -1);
        if (fa < 0 || fb < 0)
            return {};
        ++orbRequested;

        const quint32 lo = quint32(qMin(fa, fb));
        const quint32 hi = quint32(qMax(fa, fb));
        const quint64 key = (quint64(hi) << 32) | lo;
        const auto hit = orbCache.constFind(key);
        if (hit != orbCache.constEnd())
            return hit.value();

        foldercompare::OrbMatch r;
        if (!m_files[fa].orbDescriptors.empty() && !m_files[fb].orbDescriptors.empty()) {
            dedup::OrbVerifyOptions vopt;
            vopt.minInliers     = m_orbMinInliers;
            vopt.minInlierRatio = m_orbMinInlierRatio;
            const dedup::OrbVerifyResult v = dedup::verifyOrbPair(
                m_files[fa].orbDescriptors, m_files[fa].orbPoints,
                m_files[fb].orbDescriptors, m_files[fb].orbPoints, vopt);
            r.inliers     = v.inliers;
            r.inlierRatio = v.inlierRatio;
            /* The next buildPairsFromFiles will ask the same pair, don't let it count again. */
            m_orbVerifyCache.insert(key, v);
        }
        orbCache.insert(key, r);
        ++orbComputed;
        return r;
    };

    const foldercompare::Analysis an = foldercompare::analyze(roots, items, opt);
    cmpCount += an.comparisons.size();
    for (const foldercompare::Comparison &cmp : an.comparisons) {
        if (cmp.a < 0 || cmp.b < 0) continue;
        const foldercompare::DirEntry &A = an.dirs[cmp.a];
        const foldercompare::DirEntry &B = an.dirs[cmp.b];

        switch (cmp.decision) {
        case foldercompare::Decision::KeepA:
        case foldercompare::Decision::KeepB: {
            const bool keepA = (cmp.decision == foldercompare::Decision::KeepA);
            const QString keepDir = keepA ? A.path : B.path;
            const QString subDir  = keepA ? B.path : A.path;
            recordFolderDecision(keepDir, subDir);
            logDetail(QStringLiteral("[%1] Collection judgment: Reserve %2 / Subset %3 (%4)")
                        .arg(nowStr(), QFileInfo(keepDir).fileName(),
                             QFileInfo(subDir).fileName(), cmp.note));
            break;
        }
        case foldercompare::Decision::None:
            logDetail(QStringLiteral("[%1] Directory pair %2 vs %3: no collection relationship (similar to %4/%5)")
                        .arg(nowStr(), QFileInfo(A.path).fileName(), QFileInfo(B.path).fileName())
                        .arg(cmp.bToA.matched).arg(cmp.bToA.nB));
            break;
        case foldercompare::Decision::Manual:
            m_folderManualViews << foldercompare::makeView(cmp, A, B, an);
            m_folderManualDirs << qMakePair(A.path, B.path);
            logDetail(QStringLiteral("[%1] Collection determination requires manual labor: %2 vs %3 (%4)")
                        .arg(nowStr(), QFileInfo(A.path).fileName(),
                             QFileInfo(B.path).fileName(), cmp.note));
            break;
        default:
            break;
        }
    }
    logLine(QStringLiteral("[%1] Folder pairs: %2 (%3 auto / %4 manual)")
                .arg(nowStr()).arg(cmpCount).arg(m_folderKeep.size()).arg(m_folderManualViews.size()));
    logDetail(QStringLiteral("[%1] ORB matching: request %2 times, actual calculation %3 times (hit cache %4 times)")
                .arg(nowStr()).arg(orbRequested).arg(orbComputed)
                .arg(orbRequested - orbComputed));
}

void ImageDeduplicateWindow::applyFolderOrdering()
{
    if (m_folderKeep.isEmpty())
        return;
    /*
     * In Deferred (import sorting), A/B has the meaning of "structural basis/sorting target" and cannot be swapped for sorting;
     * remove loadPairSession of cover is also Deferred.
     */
    if (m_fileOpMode != FileOpMode::Immediate || m_importSessionActive)
        return;

    std::unique_lock<std::shared_mutex> lk(m_mutex);
    MMutexScope mScope(g_iwdMMutexDepth);

    int swapped = 0;
    for (const shared_ptr<PairInfo> &p : m_pairs) {
        if (!p) continue;
        std::lock_guard<std::mutex> lkState(p->stateMutex);
        if (p->state != PairState::Pending) continue;

        const QString keep = folderKeepDirFor(p->idxA, p->idxB);
        if (keep.isEmpty()) continue;

        const QString topA = topDirPathOfFile(p->idxA);
        const QString topB = topDirPathOfFile(p->idxB);
        if (topA == keep || topB != keep) continue;

        // Let the collection side be ranked at A: remove B (= reserved A) is the "reserved collection"
        std::swap(p->idxA, p->idxB);
        p->displayPairReady = false;
        p->displayPairA = QImage();
        p->displayPairB = QImage();
        ++swapped;
    }

    if (swapped > 0) {
        logDetail(QStringLiteral("[%1] Collection priority: %2 pairs are rearranged according to collection direction").arg(nowStr()).arg(swapped));
        rebuildPairList();
    }
}

void ImageDeduplicateWindow::finishFolderDecisionsAndBuildPairs()
{
    if (!m_waitingFolderDecision)
        return;

    QElapsedTimer finishTimer;
    finishTimer.start();

    int epoch = -1;
    {
        std::unique_lock<std::shared_mutex> lk(m_mutex);
        MMutexScope mScope(g_iwdMMutexDepth);
        m_waitingFolderDecision = false;
        epoch = m_folderPendingEpoch;
        m_folderPendingEpoch = -1;
        if (epoch != m_dataEpoch)
            return;
        /*
         * Here **no more rebuilding** the image pair: the scan phase has already been built (see the note of onWorkerScanFinished).
         * The directory direction only determines two things - who is A/B on the left, and who belongs to the complete duplicate, and does not change "which pairs are similar".
         *
         * Exception: directory pair by jump. The user presses jump, which means "There is no comparison between these two directories."
         * Therefore, the pairs in this group should be deleted entirely, instead of being inserted into "scattered pairs" as before and allowing the user to decide one by one.
         * Must be done before applyFolderOrdering / autoMoveExactDuplicates——
         * Otherwise they will be positioned and used as complete duplicate candidates to move files.
         */
        const int dropped = dropPairsBetweenJumpedFolders();
        if (dropped > 0) {
            logDetail(QStringLiteral("[%1] The %2 pair directory has been skipped: remove the %3 pair similar pictures between them")
                        .arg(nowStr()).arg(m_folderManualSkipped.size()).arg(dropped));
        }
    }

    /*
     * The order cannot be reversed (the same reason as in onWorkerScanFinished):
     * First move the collection direction just set by the user to the A position, then move it and repeat completely -
     * autoMoveExactDuplicates only starts when "A is the collection side".
     */
    applyFolderOrdering();

    int resMoved = 0;
    {
        std::unique_lock<std::shared_mutex> lk(m_mutex);
        MMutexScope mScope(g_iwdMMutexDepth);
        autoMoveExactDuplicates();
        // After manually selecting the direction, those pairs with the same bytes that "have no direction when creating the pair" need to be removed here and moved away.
        pruneDirectedExactDuplicates();
        resMoved = dedupeResourceFiles();
    }
    /*
     * Pairs with exactly the same pixels (pix==0) but different bytes will be moved here [no longer] automatically.
     *
     * In the past, this section would adjust autoRemovePixelIdenticalPairs(), and align pix==0 according to the collection direction.
     * Moved into duplicate - so this batch of pairs neither entered the comparison list nor had the opportunity to be processed according to the new rules (leaving the small ones).
     * Now left to the user auto remove: The user clicks and keeps the smaller copy according to the file size; wants to keep the collection
     * Just check Ignore Size (fixed deletion B). The user will remain in the list without clicking and will not disappear out of thin air.
     *
     * Why not decide for the user in the automatic phase: "Which side of the batch should be kept" and the collection direction may be opposite
     * (If the collection is a large re-encoded file), if the program is moved incorrectly, there will be no prompt and no way to review it.
     */
    if (resMoved > 0) {
        logDetail(QStringLiteral("[%1] Resource file: %2 duplicates moved into duplicate")
                    .arg(nowStr()).arg(resMoved));
    }

    // After the placement, the entire table is rearranged: the directory key has nothing to do with the direction, but the change of A/B in the group must be reflected in the list
    {
        /*
         * This step is O(N log N) on the UI thread (35000 pairs need to be compared hundreds of thousands of times),
         * Once it exceeds 500ms, write a line to avoid "the interface seems to be dead after selecting the directory" and become a no-brainer.
         */
        QElapsedTimer sortTimer;
        sortTimer.start();
        sortPairsFromIndex(/*startIndex=*/0, epoch);
        const qint64 sortMs = sortTimer.elapsed();
        if (sortMs > 500) {
            logDetail(QStringLiteral("[Slow operation] Rearrangement after directory placement %1 takes time %2ms")
                        .arg(m_pairs.size()).arg(sortMs), true);
        }
    }

    rebuildPairList();

    if (!m_pairs.empty()) {
        /*
         * Lock order convention (see displayPairByIndex internal notes): background pix diff final
         * sortPairsFromIndex is "first m_mutex (exclusive) then currentIndexMutex";
         * displayPairByIndex needs to take the m_mutex shared lock internally - so it [must] be in
         * Called outside currentIndexMutex, hold currentIndexMutex to wait for m_mutex
         * It's lock order reversal. In the half-selection mode, pix diff is always running in the background while the user is selecting the direction.
         * After selecting the last direction, the ending happens to collide with the background rearrangement -> the two threads are permanently equal to each other,
         * The interface is completely stuck.
         *
         * Here we only put "read current subscript + search for Pending" into the short scope.
         * displayPairByIndex itself is taken out of the lock.
         */
        int start = -1;
        {
            std::lock_guard<std::mutex> lk(currentIndexMutex);
            start = m_currentIndex;
            if (start < 0 || start >= (int)m_pairs.size()) {
                start = findNextPending();   // There is no current pair yet (theoretically it won't happen)
                if (start < 0 || start >= (int)m_pairs.size())
                    start = 0;
            }
        }
        displayPairByIndex(start, epoch);
        logDetail(QStringLiteral("[%1] Directory direction applied: %2 directory pairs, still positioned at pair %3")
                    .arg(nowStr()).arg(m_folderKeep.size()).arg(start));
    } else {
        showNoMorePairs();
    }

    if (!m_pixDiffPhaseStarted && !m_pairs.empty())
        startPixelDiffPhaseForFolderMode(epoch);

    createFloatingLabel(this, QStringLiteral("Directory direction applied: %1 pair").arg(m_folderKeep.size()));

    if (finishTimer.elapsed() > 1000) {
        logDetail(QStringLiteral("[Slow operation] Directory selection ending time takes %1ms (including positioning/shifting repetition/rearrangement/rebuilding list)")
                    .arg(finishTimer.elapsed()), true);
    }

    /*
     * All manual selections are completed -> a confirmation window pops up.
     *
     * Non-modal (show instead of exec): The file movement/pairing has just been completed here, and there are pix diff to run later.
     * Using a modal box will block the entire process until the user clicks OK. The user sees "what was selected and how much was moved",
     * Click Close.
     */
    {
        int manualCount = 0;
        for (int i = 0; i < m_folderManualDirs.size(); ++i) {
            if (!m_folderManualSkipped.contains(i))
                ++manualCount;
        }
        const int skippedCount = m_folderManualSkipped.size();

        QString text = QStringLiteral("Directory selection is complete. \n\n"
                                      "· Total number of directory pairs: %1\n"
                                      "· Reserved direction specified: %2\n"
                                      "· Skipped (jump): %3\n"
                                      "· Picture pairs participating in comparison: %4\n"
                                      "· This time, duplicate: %5 is automatically moved (completely repeated) \n")
                           .arg(m_folderManualDirs.size())
                           .arg(manualCount)
                           .arg(skippedCount)
                           .arg(m_pairs.size())
                           .arg(m_exactDupMoves.size());

        if (skippedCount > 0) {
            text += QStringLiteral("\n **No comparison** is made between the skipped directory pairs:"
                                   "Similar pictures between them will not be entered into the list, and no files will be moved.");
        }
        text += QStringLiteral("\n\n points OK Enter picture comparison.");

        auto *box = new QMessageBox(QMessageBox::Information,
                                    QStringLiteral("Folder Compare Complete"),
                                    text, QMessageBox::Ok, this);
        box->setAttribute(Qt::WA_DeleteOnClose);
        box->setModal(false);
        box->show();
    }
}

/* Translate the manual queue into FolderCompareWidget The content to be displayed in the left list */
static QVector<FolderCompareWidget::QueueEntry> makeFolderQueue(
    const QVector<QPair<QString, QString>> &dirs,
    const QVector<foldercompare::CompareView> &views,
    const QSet<int> &skipped,
    const QHash<QString, QString> &keepMap)
{
    QVector<FolderCompareWidget::QueueEntry> q;
    q.reserve(dirs.size());
    for (int i = 0; i < dirs.size(); ++i) {
        FolderCompareWidget::QueueEntry e;
        e.dirA = dirs[i].first;
        e.dirB = dirs[i].second;
        if (i < views.size()) {
            e.countA = views[i].countA;
            e.countB = views[i].countB;
            // Draw 2x2 four pictures on each side of the queue line (first/middle/second/last), which is the "maximum 4 pictures on each side" required in the requirement.
            e.previewA = views[i].previewA;
            e.previewB = views[i].previewB;
        }
        if (skipped.contains(i)) {
            e.decision = QStringLiteral("jump");
        } else {
            const QString keep = keepMap.value(
                dirPairKeyOf(QDir::cleanPath(e.dirA).toLower(),
                             QDir::cleanPath(e.dirB).toLower()));
            if (!keep.isEmpty()) {
                e.decision = (keep == QDir::cleanPath(e.dirA).toLower())
                                 ? QStringLiteral("A") : QStringLiteral("B");
            }
        }
        q << e;
    }
    return q;
}

void ImageDeduplicateWindow::presentNextFolderCompare()
{
    if (m_folderManualIndex >= m_folderManualViews.size()) {
        if (m_folderCompareWidget)
            m_folderCompareWidget->hide();
        finishFolderDecisionsAndBuildPairs();
        return;
    }

    if (!m_folderCompareWidget) {
        m_folderCompareWidget = new FolderCompareWidget(nullptr);
        m_folderCompareWidget->setWindowFlag(Qt::Window, true);

        connect(m_folderCompareWidget, &FolderCompareWidget::keepA, this, [this]() {
            const int i = m_folderManualIndex;
            if (i >= 0 && i < m_folderManualDirs.size()) {
                m_folderManualSkipped.remove(i);
                recordFolderDecision(m_folderManualDirs[i].first, m_folderManualDirs[i].second);
            }
            ++m_folderManualIndex;
            presentNextFolderCompare();
        });
        connect(m_folderCompareWidget, &FolderCompareWidget::keepB, this, [this]() {
            const int i = m_folderManualIndex;
            if (i >= 0 && i < m_folderManualDirs.size()) {
                m_folderManualSkipped.remove(i);
                recordFolderDecision(m_folderManualDirs[i].second, m_folderManualDirs[i].first);
            }
            ++m_folderManualIndex;
            presentNextFolderCompare();
        });
        /*
         * jump: is an incomparable pair - it neither retains old conclusions nor gives new directions.
         *
         * I just write it down here; the actual elimination of "picture pairs between these two directories" is at the end.
         * (finishFolderDecisionsAndBuildPairs -> dropPairsBetweenJumpedFolders),
         * Because the pairing occurs before the directory decision is made, it is not known who will press jump at that time.
         */
        connect(m_folderCompareWidget, &FolderCompareWidget::skip, this, [this]() {
            const int i = m_folderManualIndex;
            if (i >= 0 && i < m_folderManualDirs.size()) {
                const auto &pair = m_folderManualDirs[i];
                clearFolderDecision(pair.first, pair.second);
                m_folderManualSkipped.insert(i);
            }
            ++m_folderManualIndex;
            presentNextFolderCompare();
        });
        connect(m_folderCompareWidget, &FolderCompareWidget::previous, this, [this]() {
            if (m_folderManualIndex <= 0)
                return;
            --m_folderManualIndex;
            /*
             * To roll back, the conclusion of the previous round must be removed: otherwise the user changes his mind and presses jump,
             * The old direction remains in m_folderKeep and continues to affect the placement and auto remove.
             */
            if (m_folderManualIndex < m_folderManualDirs.size()) {
                const auto &pair = m_folderManualDirs[m_folderManualIndex];
                clearFolderDecision(pair.first, pair.second);
                m_folderManualSkipped.remove(m_folderManualIndex);
            }
            presentNextFolderCompare();
        });
        // Click on a certain pair in the list: jump directly to it (also revoke its old conclusion and let the user make a new decision)
        connect(m_folderCompareWidget, &FolderCompareWidget::selectIndex, this, [this](int index) {
            if (index < 0 || index >= m_folderManualViews.size())
                return;
            if (index == m_folderManualIndex)
                return;
            const auto &pair = m_folderManualDirs[index];
            clearFolderDecision(pair.first, pair.second);
            m_folderManualSkipped.remove(index);
            m_folderManualIndex = index;
            presentNextFolderCompare();
        });
        /*
         * The user uses X to close the window: all remaining directory pairs press jump to end the process and continue the process.
         * If you don't do this, m_waitingFolderDecision will always be true, and the picture pair will never be created.
         * The interface stops in the "no comparable object" state, and the entire window can only be closed.
         */
        connect(m_folderCompareWidget, &FolderCompareWidget::closedByUser, this, [this]() {
            if (!m_waitingFolderDecision)
                return;
            const int left = int(m_folderManualViews.size()) - m_folderManualIndex;
            if (left > 0) {
                logDetail(QStringLiteral("[%1] Folder Compare is closed: remaining %2 processes the directory as jump")
                            .arg(nowStr()).arg(left));
            }
            for (int k = m_folderManualIndex; k < m_folderManualDirs.size(); ++k) {
                const auto &pair = m_folderManualDirs[k];
                clearFolderDecision(pair.first, pair.second);
                m_folderManualSkipped.insert(k);
            }
            m_folderManualIndex = int(m_folderManualViews.size());
            finishFolderDecisionsAndBuildPairs();
        });
    }

    const int i = m_folderManualIndex;
    m_folderCompareWidget->setQueueInfo(i, m_folderManualViews.size());
    m_folderCompareWidget->setQueue(makeFolderQueue(m_folderManualDirs, m_folderManualViews,
                                                  m_folderManualSkipped, m_folderKeep), i);
    m_folderCompareWidget->setView(m_folderManualViews[i]);
    m_folderCompareWidget->show();
    m_folderCompareWidget->raise();
    m_folderCompareWidget->activateWindow();
}

void ImageDeduplicateWindow::on_btn_next_clicked()
{
    goToNextPair();
}

