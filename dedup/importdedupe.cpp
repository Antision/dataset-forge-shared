#include "importdedupe.h"
#include "imagededuplicatewindow.h"
#include "dedupworker.h"
#include "deduputils.h"
#include "dedupenv.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>

using importdedupe::Disp;
using importdedupe::FileOp;
using importdedupe::ImportDedupeSession;
using importdedupe::Level;
using importdedupe::PairDecision;
using importdedupe::ScannedFile;
using importdedupe::ScanResult;

namespace {

/* ==================================================================
 * basic tools
 * ================================================================== */

QString tsStr()
{
    return QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss");
}

/*
 * Path normalization key: It is used for all judgments of "whether this path is the same".
 * Windows is not case-sensitive, so it is uniformly converted to lowercase; the delimiter is unified to '/'.
 */
QString normKey(const QString &path)
{
    QString p = QDir::cleanPath(QDir::toNativeSeparators(path.trimmed()));
    p.replace(QLatin1Char('\\'), QLatin1Char('/'));
    return p.toLower();
}

QString joinPath(const QString &root, const QString &rel)
{
    return QDir::cleanPath(QDir::toNativeSeparators(root) + QLatin1Char('/') + rel);
}

bool isImageFile(const QString &absPath)
{
    const QString suffix = QFileInfo(absPath).suffix().toLower();
    return dedup::supportedExtensions().contains(suffix);
}

/*
 * Volume identification: Only moves on the same volume can be done in one step with QFile::rename.
 * The drive letter takes the first two characters; UNC(\\server\share\...) takes server+share.
 */
QString volumeKeyOf(const QString &path)
{
    QString p = QDir::toNativeSeparators(QFileInfo(path).absoluteFilePath());
    if (p.startsWith(QStringLiteral("\\\\"))) {
        const QStringList parts = p.mid(2).split(QLatin1Char('\\'), Qt::SkipEmptyParts);
        if (parts.size() >= 2) return (parts[0] + QLatin1Char('/') + parts[1]).toLower();
        return p.toLower();
    }
    return p.left(2).toUpper();
}

enum class CmpResult { Equal, Different, Error };

/*
 * Compare two files byte by byte (hashes are only used for filtering, and the final consistency is based on bytes - to avoid misjudgments due to hash collisions).
 */
CmpResult compareTwoFiles(const QString &a, const QString &b, QString *err)
{
    QFileInfo fa(a), fb(b);
    if (!fa.exists()) { if (err) *err = QStringLiteral("File does not exist: %1").arg(a); return CmpResult::Error; }
    if (!fb.exists()) { if (err) *err = QStringLiteral("File does not exist: %1").arg(b); return CmpResult::Error; }
    if (fa.size() != fb.size()) return CmpResult::Different;

    QFile f1(a), f2(b);
    if (!f1.open(QIODevice::ReadOnly)) {
        if (err) *err = QStringLiteral("Unable to read: %1 (%2)").arg(a, f1.errorString());
        return CmpResult::Error;
    }
    if (!f2.open(QIODevice::ReadOnly)) {
        if (err) *err = QStringLiteral("Unable to read: %1 (%2)").arg(b, f2.errorString());
        return CmpResult::Error;
    }

    constexpr qint64 kChunk = 1 << 20;   // 1MB
    QByteArray ba, bb;
    while (!f1.atEnd()) {
        ba = f1.read(kChunk);
        bb = f2.read(kChunk);
        if (ba.size() != bb.size()) return CmpResult::Different;
        if (ba.isEmpty()) break;
        if (std::memcmp(ba.constData(), bb.constData(), static_cast<size_t>(ba.size())) != 0)
            return CmpResult::Different;
    }
    return CmpResult::Equal;
}

/*
 * Candidates for conflicting name changes: name.ext -> name_1.ext -> name_2.ext ...
 * When the source file does not have an extension, it becomes 001 -> 001_1 (the behavior clearly required in the requirements).
 */
QString withSuffixNumber(const QString &path, int n)
{
    QFileInfo fi(path);
    const QString dir = fi.absolutePath();
    const QString base = fi.completeBaseName();
    const QString suffix = fi.suffix();
    QString name = base + QLatin1Char('_') + QString::number(n);
    if (!suffix.isEmpty()) name += QLatin1Char('.') + suffix;
    return QDir(dir).filePath(name);
}

/* Is there a section named component in dir (or the entire path) (ignore case) */
bool pathHasComponent(const QString &path, const QString &component)
{
    const QString norm = QDir::cleanPath(QDir::toNativeSeparators(path));
    const QStringList parts = norm.split(QRegularExpression(QStringLiteral("[\\\\/]")),
                                         Qt::SkipEmptyParts);
    for (const QString &p : std::as_const(parts)) {
        if (p.compare(component, Qt::CaseInsensitive) == 0) return true;
    }
    return false;
}

/* Directories to be skipped during scanning: normal dedup’s quarantine area and the script’s backup recovery directory */
bool isSkippedDirName(const QString &name)
{
    if (name.compare(QStringLiteral("duplicate"), Qt::CaseInsensitive) == 0) return true;
    if (name.startsWith(QStringLiteral(".recycle_bin"), Qt::CaseInsensitive)) return true;
    /*
     * not_in_a is the parking area for "B exclusive" files and does not belong to the gallery content to be organized.
     * If you don’t skip it, next time import will treat it as an ordinary B file and compare it again: if the content is the same as a picture in A
     * If they are consistent, it will be judged as "binary duplication". Delete the one A, and then move the file in the parking area back to the work directory.
     * It's like reversing the results of the last quarantine. Therefore, the entire not_in_a tree will not be swept.
     */
    if (name.compare(QStringLiteral("not_in_a"), Qt::CaseInsensitive) == 0) return true;
    /* Unzip the conflict temporary storage area: it contains files whose ownership has not been decided yet and cannot be used as the content of the work. */
    if (name.compare(QStringLiteral(".temp"), Qt::CaseInsensitive) == 0) return true;
    return false;
}

/* ==================================================================
 * Phase 1: Recursive scanning (all file types, excluding quarantine directories/symbolic links/signature caches)
 * ================================================================== */

void collectRootFiles(const QString &root,
                      bool fromA,
                      ScanResult &res,
                      const std::function<void(const QString &, Level)> &log,
                      const std::atomic<bool> &cancel)
{
    const QString cleanRoot = QDir::cleanPath(QDir::toNativeSeparators(root));
    QVector<ScannedFile> found;

    /*
     * Progress log (throttled to 2 seconds).
     *
     * Large directory scans may last several minutes, periodically reporting "how many files have been collected", leaving the log window
     * It can reflect progress instead of no output for a long time.
     */
    qint64 lastProgressMs = QDateTime::currentMSecsSinceEpoch();
    qint64 seen = 0;
    const QChar which = fromA ? QLatin1Char('A') : QLatin1Char('B');

    QDirIterator it(cleanRoot, QDir::Files | QDir::NoDotAndDotDot,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        if (cancel.load()) return;
        const QString path = it.next();
        ++seen;
        const QFileInfo fi(path);

        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        if (nowMs - lastProgressMs >= 2000) {
            lastProgressMs = nowMs;
            log(QStringLiteral("[Phase 1] Scanning %1: %2 files have been traversed…").arg(which).arg(seen),
                Level::Detail);
        }

        // The things in the isolation directory (duplicate / .recycle_bin*) do not belong to the gallery content
        const QString relToRoot = QDir(cleanRoot).relativeFilePath(fi.absoluteFilePath());
        {
            bool skip = false;
            const QStringList parts = QDir::fromNativeSeparators(relToRoot)
                                          .split(QLatin1Char('/'), Qt::SkipEmptyParts);
            for (int i = 0; i + 1 < parts.size(); ++i) {          // The last paragraph is the file name
                if (isSkippedDirName(parts[i])) { skip = true; break; }
            }
            if (skip) { ++res.skippedQuarantine; continue; }
        }

        if (fi.isSymLink()) { ++res.skippedSymlinks; continue; }

        // The feature cache file is not gallery content, do not treat it as a "file" to compare/move
        if (fi.fileName().compare(QStringLiteral("image_features.tscch"),
                                  Qt::CaseInsensitive) == 0) {
            ++res.skippedCacheFiles;
            continue;
        }

        ScannedFile sf;
        sf.fromA   = fromA;
        sf.rel     = QDir::fromNativeSeparators(relToRoot);
        sf.abs     = fi.absoluteFilePath();
        sf.size    = fi.size();
        sf.mtimeMs = fi.lastModified().toMSecsSinceEpoch();
        found.push_back(std::move(sf));
    }

    /*
     * The order of elements within the group = scanning order, and the scanning order must be determined:
     * According to the natural order of relative paths (A all come first, B all come last).
     * In this way, the rule "take the first element in the group as priority" will get the same result every time it is run.
     */
    std::sort(found.begin(), found.end(), [](const ScannedFile &a, const ScannedFile &b) {
        return ImportDedupeSession::naturalKey(a.rel) < ImportDedupeSession::naturalKey(b.rel);
    });

    for (ScannedFile &sf : found)
        res.files.push_back(std::move(sf));

    log(QStringLiteral("[%1] Scan %2: Collect %3 files")
            .arg(fromA ? QStringLiteral("A") : QStringLiteral("B"))
            .arg(cleanRoot)
            .arg(found.size()),
        Level::Info);
}

/* ==================================================================
 * Phase 1-2: Size grouping -> SHA-256 -> Byte-by-byte verification -> Same hash group
 * ================================================================== */

void buildHashGroups(ScanResult &res,
                     const std::function<void(const QString &, Level)> &log,
                     const std::atomic<bool> &cancel)
{
    const int n = static_cast<int>(res.files.size());
    if (n <= 1) return;

    // (1) First use a rough size filter: files with the same content must be the same size, and files with unique sizes do not even need to be hashed.
    QHash<qint64, QVector<int>> bySize;
    bySize.reserve(n);
    for (int i = 0; i < n; ++i)
        bySize[res.files[i].size].push_back(i);

    QVector<int> toHash;
    for (auto it = bySize.constBegin(); it != bySize.constEnd(); ++it) {
        if (it.value().size() >= 2)
            toHash += it.value();
    }

    log(QStringLiteral("[Phase 1] A total of %1 files; there are duplicate candidates of size %2, start counting SHA-256")
            .arg(n).arg(toHash.size()),
        Level::Info);

    // (2) Hash (concurrency; I/O here is the most time-consuming section)
    std::atomic<int> shaReused{0};
    if (!toHash.isEmpty()) {
        /*
         * First look at the current_sha256.json: left by the downloader. There is already "path + size +" in it.
         * Modification time + SHA-256". If all three are correct, there is no need to read the document again——
         * This step can save most of the I/O in the large directory.
         * Only SHA is saved and does not replace the visual characteristics of tscch (pHash/ORB), so the visual comparison remains as usual.
         */
        const QHash<QString, dedup::ShaRecordEntry> shaRecords =
            dedup::loadShaRecords(QStringList{res.rootA, res.rootB});

        QVector<QString> paths;
        paths.reserve(toHash.size());
        for (int idx : std::as_const(toHash))
            paths.push_back(res.files[idx].abs);

        std::atomic<int> done{0};
        std::atomic<qint64> lastProgressMs{QDateTime::currentMSecsSinceEpoch()};
        const int totalToHash = paths.size();
        const QVector<QByteArray> digests = QtConcurrent::blockingMapped(
            paths, [&done, &cancel, &log, &lastProgressMs, totalToHash,
                    &shaRecords, &shaReused](const QString &p) -> QByteArray {
                if (cancel.load()) return QByteArray();

                {
                    const QFileInfo fi(p);
                    QByteArray cached;
                    if (dedup::shaRecordFor(shaRecords, p, fi.size(),
                                            fi.lastModified().toMSecsSinceEpoch(), &cached)) {
                        shaReused.fetch_add(1);
                        done.fetch_add(1);
                        return cached;
                    }
                }

                bool ok = false;
                const QByteArray d = dedup::fileSHA256(p, &ok);
                const int d0 = done.fetch_add(1) + 1;

                /*
                 * The hash is the slowest part of a large directory. Report progress every 2 seconds,
                 * Let "still counting" and "already stuck" be distinguished in the log.
                 */
                const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
                qint64 prev = lastProgressMs.load(std::memory_order_relaxed);
                if (nowMs - prev >= 2000
                    && lastProgressMs.compare_exchange_strong(prev, nowMs)) {
                    log(QStringLiteral("[Phase 1] Calculate SHA-256: %1 / %2")
                            .arg(d0).arg(totalToHash),
                        Level::Detail);
                }
                return ok ? d : QByteArray();
            });

        for (int k = 0; k < toHash.size(); ++k) {
            if (cancel.load()) return;
            const QByteArray &d = digests[k];
            if (d.size() == 32)
                res.files[toHash[k]].hash = d;
            else
                ++res.hashFailures;
        }
    }

    if (shaReused.load() > 0) {
        log(QStringLiteral("[Phase 1] current_sha256.json hits %1 files (unread disk)")
                .arg(shaReused.load()),
            Level::Info);
    }

    // (3) Group by (size, hash)
    QHash<QByteArray, QVector<int>> byHash;
    for (int idx : std::as_const(toHash)) {
        const QByteArray &h = res.files[idx].hash;
        if (h.size() != 32) continue;      // Files that cannot be read will not participate in the grouping
        byHash[h].push_back(idx);          // toHash is already in ascending subscript order -> maintain the scanning order within the group
    }

    // (4) Confirm byte by byte, and disassemble the "hash collision but different content" by the way.
    QVector<QVector<int>> groups;
    for (auto it = byHash.constBegin(); it != byHash.constEnd(); ++it) {
        if (cancel.load()) return;

        QVector<QVector<int>> pending;
        pending.push_back(it.value());

        while (!pending.isEmpty()) {
            QVector<int> cur = pending.takeLast();
            if (cur.size() < 2) continue;

            // Verify byte by byte based on the first one (it is the "in-group priority")
            const int rep = cur[0];
            QVector<int> same{rep};
            QVector<int> different;
            for (int k = 1; k < cur.size(); ++k) {
                QString err;
                const CmpResult r = compareTwoFiles(res.files[rep].abs,
                                                    res.files[cur[k]].abs, &err);
                if (r == CmpResult::Equal)
                    same.push_back(cur[k]);
                else if (r == CmpResult::Different)
                    different.push_back(cur[k]);
                else {
                    // Unreadable: don’t merge it into any group (conservative: don’t do any moves/deletions)
                    ++res.hashFailures;
                    log(QStringLiteral("[Phase 1] Unable to compare, skipped: %1 (%2)")
                            .arg(res.files[cur[k]].abs, err), Level::Warning);
                }
            }
            if (same.size() >= 2) groups.push_back(same);
            if (different.size() >= 2) {
                ++res.collisionSplits;
                log(QStringLiteral("[Phase 1] Hash collision found: %1 files under the same hash are different byte by byte and have been disassembled")
                        .arg(different.size()), Level::Warning);
                pending.push_back(different);
            }
        }
    }

    // The order between groups is also determined: sorted by "the earliest subscript within the group"
    std::sort(groups.begin(), groups.end(), [](const QVector<int> &a, const QVector<int> &b) {
        return a.first() < b.first();
    });
    res.groups = groups;

    int dupFiles = 0;
    for (const QVector<int> &g : std::as_const(res.groups)) dupFiles += g.size() - 1;
    log(QStringLiteral("[Phase 1] Find %1 groups with the same content (involving %2 redundant copies)")
            .arg(res.groups.size()).arg(dupFiles),
        Level::Info);
}

/* ==================================================================
 * Phase 1-3: Same hash group rules -> Operation + Disposition
 * ================================================================== */

void planBinaryPhase(const ScanResult &scan,
                     QVector<FileOp> &ops,
                     QVector<Disp> &disp,
                     const std::function<void(const QString &, Level)> &log)
{
    auto makeOp = [&scan](FileOp::Kind kind, int fileIdx, const QString &target,
                          const QString &reason, const QString &origin) {
        FileOp op;
        op.kind    = kind;
        const ScannedFile &f = scan.files[fileIdx];
        op.source  = f.abs;
        op.target  = target;
        op.reason  = reason;
        op.origin  = origin;
        op.sourceSize    = f.size;
        op.sourceMtimeMs = f.mtimeMs;
        op.sourceHash    = f.hash;
        return op;
    };

    for (const QVector<int> &g : std::as_const(scan.groups)) {
        QVector<int> aMembers, bMembers;
        for (int idx : g)
            (scan.files[idx].fromA ? aMembers : bMembers).push_back(idx);

        const QString hashTag = QStringLiteral("binary:")
                                + QString::fromLatin1(scan.files[g.first()].hash.left(8).toHex());

        if (!aMembers.isEmpty() && !bMembers.isEmpty()) {
            /* ---- Cross group: the content is in A and B at the same time ---- */
            const ScannedFile &anchor = scan.files[aMembers.first()];

            if (anchor.rel.isEmpty()) {
                log(QStringLiteral("[Phase 1] Skip ambiguous grouping (anchor relative path is empty): %1")
                        .arg(anchor.abs), Level::Error);
                continue;
            }
            const QString targetAbs = joinPath(scan.rootB, anchor.rel);

            /*
             * Priority within the group: Prioritize B members who are "already on the target path" (to avoid moving in vain),
             * Otherwise, use the first member on the B side (the order of the resulting array is the existing selection order).
             */
            int survivor = -1;
            for (int b : std::as_const(bMembers)) {
                if (scan.files[b].rel.compare(anchor.rel, Qt::CaseInsensitive) == 0) {
                    survivor = b;
                    break;
                }
            }
            if (survivor < 0) survivor = bMembers.first();

            if (aMembers.size() > 1) {
                QStringList cands;
                for (int a : std::as_const(aMembers)) cands << scan.files[a].rel;
                log(QStringLiteral("[Phase 1] Group %1 has multiple candidate paths (ambiguity) on the A side: %2;"
                                   "Take the first one in the order of the result array as the target structure of B: %3")
                        .arg(hashTag, cands.join(QStringLiteral(" | ")), anchor.rel),
                    Level::Warning);
            }

            // All copies of the A side are put into the recycle bin (the content has been retained by the B side)
            for (int a : std::as_const(aMembers)) {
                ops.push_back(makeOp(FileOp::Kind::Trash, a,
                                     QString(),
                                     QStringLiteral("The binary content of the B side is exactly the same, and the copy of the A side is put into the recycle bin."),
                                     hashTag));
                disp[a] = Disp::Trash;
            }
            // B side redundant copies into the recycle bin
            for (int b : std::as_const(bMembers)) {
                if (b == survivor) continue;
                ops.push_back(makeOp(FileOp::Kind::Trash, b,
                                     QString(),
                                     QStringLiteral("Extra copies in the same hash group (only one copy of the entire group is kept)"),
                                     hashTag));
                disp[b] = Disp::Trash;
            }
            // Survivor falls on path relative to A
            if (scan.files[survivor].rel.compare(anchor.rel, Qt::CaseInsensitive) == 0) {
                disp[survivor] = Disp::InPlaceAtTarget;
                log(QStringLiteral("[Phase 1] Grouping %1: represents that the file is already at the target location and will not be moved repeatedly: %2")
                        .arg(hashTag, scan.files[survivor].abs), Level::Detail);
            } else {
                ops.push_back(makeOp(FileOp::Kind::Move, survivor, targetAbs,
                                     QStringLiteral("Binary matching: merge into B according to the relative path of A"),
                                     hashTag));
                disp[survivor] = Disp::MoveToTarget;
            }
        } else if (!bMembers.isEmpty()) {
            /* ---- Exists only in B:, leaving only one representative in the whole group, processed as B unique file ---- */
            const int survivor = bMembers.first();
            for (int b : std::as_const(bMembers)) {
                if (b == survivor) continue;
                ops.push_back(makeOp(FileOp::Kind::Trash, b,
                                     QString(),
                                     QStringLiteral("Only exists in the same hash group B, and only one representative is retained in the group"),
                                     hashTag));
                disp[b] = Disp::Trash;
            }
            disp[survivor] = Disp::Unhandled;   // Later, press "B Exclusive" to enter not_in_a
        } else {
            /* ---- Only exists in A: and keeps one representative in A, and the rest go into the recycle bin (not automatically moved into B) ---- */
            const int survivor = aMembers.first();
            for (int a : std::as_const(aMembers)) {
                if (a == survivor) continue;
                ops.push_back(makeOp(FileOp::Kind::Trash, a,
                                     QString(),
                                     QStringLiteral("Only exists in the same hash group A, and only one representative is retained in the group"),
                                     hashTag));
                disp[a] = Disp::Trash;
            }
            disp[survivor] = Disp::KeepInA;
        }
    }
}

/* ==================================================================
 * Phase 2: Integrate the user’s judgment in the window into the plan
 * ================================================================== */

void planDecisionPhase(const ScanResult &scan,
                       const QHash<QString, int> &indexByPath,
                       const QVector<PairDecision> &decisions,
                       QVector<FileOp> &ops,
                       QVector<Disp> &disp,
                       const std::function<void(const QString &, Level)> &log)
{
    auto makeOp = [&scan](FileOp::Kind kind, int fileIdx, const QString &target,
                          const QString &reason, const QString &origin, int seq) {
        FileOp op;
        op.kind    = kind;
        const ScannedFile &f = scan.files[fileIdx];
        op.source  = f.abs;
        op.target  = target;
        op.reason  = reason;
        op.origin  = origin;
        op.decisionSeq   = seq;
        op.sourceSize    = f.size;
        op.sourceMtimeMs = f.mtimeMs;
        op.sourceHash    = f.hash;
        return op;
    };

    for (const PairDecision &d : std::as_const(decisions)) {
        const int ia = indexByPath.value(normKey(d.pathA), -1);
        const int ib = indexByPath.value(normKey(d.pathB), -1);
        if (ia < 0 || ib < 0) {
            log(QStringLiteral("[Phase 2] There are files that have not been scanned in the judgment results, and the pair has been ignored: %1 / %2")
                    .arg(d.pathA, d.pathB), Level::Warning);
            continue;
        }
        if (!scan.files[ia].fromA || scan.files[ib].fromA) {
            log(QStringLiteral("[Phase 2] The picture pair is not A-B cross-root combination, ignored: %1 / %2")
                    .arg(d.pathA, d.pathB), Level::Error);
            continue;
        }

        const QString origin = QStringLiteral("pair:") + scan.files[ia].abs;
        const QString targetAbs = joinPath(scan.rootB, scan.files[ia].rel);

        const PairState st = static_cast<PairState>(d.state);
        const quint8 own = ownRemovalBits(st, quint8(d.removedMask));

        /*
         * Composite state: Failure pair "only delete one side".
         *
         * state will stop at Invalid* (so that the list can still click back to the pair that caused the problem), deletion will only be recorded in
         * removedMask inside. Here is only Trash, no homing is done: the other side has been processed by other pairs.
         * It is no longer possible to "preserve and move the path to A".
         */
        if (isInvalidPairState(st)) {
            if (own & SideBitA) {
                ops.push_back(makeOp(FileOp::Kind::Trash, ia, QString(),
                                     QStringLiteral("Manual comparison (remove A on failed pair)"),
                                     origin, d.seq));
                disp[ia] = Disp::Trash;
            }
            if (own & SideBitB) {
                ops.push_back(makeOp(FileOp::Kind::Trash, ib, QString(),
                                     QStringLiteral("Manual comparison (remove B on failed pair)"),
                                     origin, d.seq));
                disp[ib] = Disp::Trash;
            }
            continue;
        }

        switch (st) {
        case PairState::RemovedB:
            /*
             * Keep the files of A version: A [in place], and only delete the duplicates of B.
             *
             * A does not move to the target path of B in advance: deduplicate The convention of import is
             * "The program is only responsible for deleting duplicates and moving files in B. The final import is done by the user themselves"
             * (The user will overwrite the entire A directory later), so the A side will not move.
             */
            ops.push_back(makeOp(FileOp::Kind::Trash, ib, QString(),
                                 QStringLiteral("Manual comparison (remove B): Determined to be duplicated with A"),
                                 origin, d.seq));
            disp[ib] = Disp::Trash;
            disp[ia] = Disp::KeepInA;   // Stay in A and no longer participate in the "unmatched" rules
            break;

        case PairState::RemovedA:
            /* Keep the B version: The files of B fall on the relative path of A, and the duplicates of A go to the recycle bin. */
            ops.push_back(makeOp(FileOp::Kind::Trash, ia, QString(),
                                 QStringLiteral("Manual comparison (remove A): Determined to be duplicated with B"),
                                 origin, d.seq));
            disp[ia] = Disp::Trash;
            ops.push_back(makeOp(FileOp::Kind::Move, ib, targetAbs,
                                 QStringLiteral("Manual comparison (remove A): retain the B version and return to the relative path of A"),
                                 origin, d.seq));
            disp[ib] = Disp::MoveToTarget;
            break;

        case PairState::RemovedBoth:
            ops.push_back(makeOp(FileOp::Kind::Trash, ia, QString(),
                                 QStringLiteral("Manual comparison (remove both)"),
                                 origin, d.seq));
            disp[ia] = Disp::Trash;
            ops.push_back(makeOp(FileOp::Kind::Trash, ib, QString(),
                                 QStringLiteral("Manual comparison (remove both)"),
                                 origin, d.seq));
            disp[ib] = Disp::Trash;
            break;

        default:
            /*
             * jump(skip)/unprocessed Pending/Invalid*(the file has been processed by another pair):
             * No operation occurs here, both sides are left to the "unmatched" rules to decide.
             */
            break;
        }
    }
}

/* ==================================================================
 * Stage three one: Unmatched files (A, exclusive entry A; B, exclusive entry not_in_a)
 * ================================================================== */

void planUnmatchedPhase(const ScanResult &scan,
                        QVector<FileOp> &ops,
                        QVector<Disp> &disp,
                        const std::function<void(const QString &, Level)> &log)
{
    for (int i = 0; i < scan.files.size(); ++i) {
        if (disp[i] != Disp::Unhandled) continue;
        const ScannedFile &f = scan.files[i];

        if (f.fromA) {
            // A exclusive: reserved in A, it is up to the user to decide whether to add B later
            disp[i] = Disp::KeepInA;
            continue;
        }

        const QString target = ImportDedupeSession::notInATargetPath(f.abs, scan.rootB);
        if (normKey(target) == normKey(f.abs)) {
            // Already in a certain not_in_a directory: keep the current level and no longer nest it
            disp[i] = Disp::KeepInA;
            log(QStringLiteral("[Phase 3] B unique file is already in not_in_a, keep it in place: %1")
                    .arg(f.abs), Level::Detail);
            continue;
        }

        FileOp op;
        op.kind    = FileOp::Kind::Move;
        op.source  = f.abs;
        op.target  = target;
        op.reason  = QStringLiteral("Unique to B (no corresponding content in A), classified into not_in_a");
        op.origin  = QStringLiteral("unmatched");
        op.sourceSize    = f.size;
        op.sourceMtimeMs = f.mtimeMs;
        op.sourceHash    = f.hash;
        ops.push_back(op);
        disp[i] = Disp::MoveToTarget;
    }
}

/* ==================================================================
 * Plan ending: conflict resolution + unified distribution of target paths
 * ================================================================== */

bool fileContentMatchesHash(const QString &path, const FileOp &op)
{
    QFileInfo fi(path);
    if (!fi.exists()) return false;
    if (op.sourceSize >= 0 && fi.size() != op.sourceSize) return false;
    if (op.sourceHash.size() != 32) return false;
    bool ok = false;
    const QByteArray h = dedup::fileSHA256(path, &ok);
    return ok && h == op.sourceHash;
}

/*
 * Organize the planned operations into their final form:
 * 1) When the same file is arranged into different operations by multiple sources, press decisionSeq to get the "last intention";
 * When it cannot be determined (the serial numbers are the same but contradictory), all destructive operations on the file will be skipped and an error will be reported.
 * 2) Those sent to the recycle bin are ranked first (they will free up the target location).
 * 3) Each move operation is assigned a target name that "does not exist now and is not scheduled in the plan";
 * For true conflicts (different contents), add the _num suffix as required and write the details into the log.
 */
bool finalizePlan(const ScanResult &scan,
                  QVector<FileOp> &ops,
                  const std::function<void(const QString &, Level)> &log)
{
    Q_UNUSED(scan);

    /* ---- 1) Aggregate by source files to resolve conflicting operations ---- */
    QHash<QString, QVector<int>> bySource;
    for (int i = 0; i < ops.size(); ++i)
        bySource[normKey(ops[i].source)].push_back(i);

    QVector<bool> alive(ops.size(), true);
    for (auto it = bySource.constBegin(); it != bySource.constEnd(); ++it) {
        const QVector<int> &v = it.value();
        if (v.size() < 2) continue;

        // Exactly the same operation (same type and same target) directly removes duplicates
        auto sameAs = [&ops](int i, int j) {
            return ops[i].kind == ops[j].kind
                   && normKey(ops[i].target) == normKey(ops[j].target);
        };

        int maxSeq = 0;
        for (int i : v) maxSeq = std::max(maxSeq, ops[i].decisionSeq);

        QVector<int> winners;
        for (int i : v) if (ops[i].decisionSeq == maxSeq) winners.push_back(i);

        bool allSame = true;
        for (int k = 1; k < winners.size(); ++k)
            if (!sameAs(winners[0], winners[k])) { allSame = false; break; }

        if (allSame) {
            /*
             * The same file is judged as the same thing by multiple pair (typically: A1 is paired with B1 and B2 at the same time,
             * The user selected remove B both times). Leave only one, otherwise the second one will hit during the execution phase
             * "The source file is no longer there" is an error in vain.
             */
            const int keep = winners.first();
            for (int i : v) alive[i] = false;
            alive[keep] = true;
            if (v.size() > 1) {
                log(QStringLiteral("[Plan] The file was repeatedly registered as the same operation and has been removed: %1")
                        .arg(ops[keep].source), Level::Detail);
            }
            continue;
        }

        // Really contradictory: Judgment based on the last operation
        if (maxSeq > 0) {
            QStringList dropped;
            for (int i : v) {
                if (i == winners[0]) continue;
                dropped << QStringLiteral("%1(%2)")
                               .arg(ops[i].kind == FileOp::Kind::Trash
                                        ? QStringLiteral("recycle bin")
                                        : QStringLiteral("move to") + ops[i].target,
                                    ops[i].reason);
            }
            const QString keptText =
                (ops[winners[0]].kind == FileOp::Kind::Trash
                     ? QStringLiteral("recycle bin")
                     : QStringLiteral("move to") + ops[winners[0]].target)
                + QStringLiteral("(%1)").arg(ops[winners[0]].reason);
            log(QStringLiteral("[Plan] Conflict resolution: %1 has multiple operations scheduled at the same time [%2];"
                               "Keep %4 according to the user's last operation (serial number %3), and ignore the rest.")
                    .arg(ops[winners[0]].source, dropped.join(QStringLiteral(" / ")))
                    .arg(maxSeq).arg(keptText),
                Level::Warning);
            for (int i : v) alive[i] = false;
            alive[winners[0]] = true;
        } else {
            log(QStringLiteral("[Plan] There are conflicting operations that cannot be resolved. All destructive operations on this file have been skipped: %1")
                    .arg(ops[winners[0]].source), Level::Error);
            for (int i : v) alive[i] = false;
        }
    }

    QVector<FileOp> keptOps;
    for (int i = 0; i < ops.size(); ++i)
        if (alive[i]) keptOps.push_back(ops[i]);

    /* ---- 2) Recycle bin operations are ranked first ---- */
    std::stable_sort(keptOps.begin(), keptOps.end(), [](const FileOp &a, const FileOp &b) {
        if (a.kind != b.kind) return a.kind == FileOp::Kind::Trash;
        return normKey(a.source) < normKey(b.source);
    });

    /* ---- 3) Target allocation of mobile operations ---- */
    QSet<QString> vacated;          // All paths that will be vacated
    for (const FileOp &op : std::as_const(keptOps))
        vacated.insert(normKey(op.source));

    QSet<QString> reserved;         // Targets named in the plan
    QVector<FileOp> finalOps;
    finalOps.reserve(keptOps.size());

    for (const FileOp &rawOp : std::as_const(keptOps)) {
        FileOp op = rawOp;

        if (op.kind == FileOp::Kind::Trash) {
            finalOps.push_back(op);
            continue;
        }

        // Already at the target position: no repeated movement
        if (normKey(op.source) == normKey(op.target)) {
            log(QStringLiteral("[Plan] Already at the target position, skipping movement: %1").arg(op.source), Level::Detail);
            continue;
        }

        const QString targetKey = normKey(op.target);
        const bool onDisk = QFileInfo::exists(op.target);
        const bool taken  = reserved.contains(targetKey);

        if (!onDisk && !taken) {
            reserved.insert(targetKey);
            finalOps.push_back(op);
            continue;
        }

        // The target is occupied by a file "planned to be moved": just wait for it to make room without changing its name.
        if (onDisk && !taken && vacated.contains(targetKey)
            && targetKey != normKey(op.source)) {
            reserved.insert(targetKey);
            log(QStringLiteral("[Plan] The target is currently occupied, but the placeholder file has also been removed in this plan. Execute in order: %1")
                    .arg(op.target), Level::Detail);
            finalOps.push_back(op);
            continue;
        }

        // The target already has exactly the same content: do not make a second copy, treat the source file as a duplicate copy
        if (onDisk && !taken && fileContentMatchesHash(op.target, op)) {
            log(QStringLiteral("[Plan] The same content already exists in the target location, and the source file is processed as a duplicate copy (recycle bin): %1 -> %2")
                    .arg(op.source, op.target), Level::Warning);
            op.kind   = FileOp::Kind::Trash;
            op.reason += QStringLiteral("(The same content already exists in the target and will be treated as a duplicate copy)");
            op.target.clear();
            finalOps.push_back(op);
            continue;
        }

        // True conflict: add _num suffix and keep the extension
        QString cand;
        int n = 1;
        do {
            cand = withSuffixNumber(op.target, n++);
        } while (QFileInfo::exists(cand) || reserved.contains(normKey(cand)));

        const QString conflictReason =
            taken ? QStringLiteral("Another task in the plan has named this target path")
                  : QStringLiteral("The destination path is already occupied by a file with different content");
        log(QStringLiteral("[Plan] Path conflict: Source=%1 | Original plan target=%2 | Conflict=%3 | Actual adoption=%4 | Reason=%5")
                .arg(op.source, op.target,
                     taken ? QStringLiteral("(Already booked in the plan)") : op.target,
                     cand, conflictReason),
            Level::Warning);

        op.target = cand;
        reserved.insert(normKey(cand));
        finalOps.push_back(op);
    }

    ops = finalOps;
    return true;
}

/* ==================================================================
 * Execution: Recycle Bin/Move (including cross-disk safe copy)
 * ================================================================== */

/*
 * Check the source file before execution: it must still be there, the size has not changed, and the content has not changed.
 * The user may have manually modified the file between planning and execution (especially if it took a long time to close the window after phase one).
 * At this point there is no way to tell whether it is still the original duplicate file and it is safer to skip than move by mistake.
 */
bool verifySourceUnchanged(const FileOp &op, QString *err)
{
    QFileInfo fi(op.source);
    if (!fi.exists()) {
        *err = QStringLiteral("The source file does not exist (may have been moved or deleted by an external program)");
        return false;
    }
    if (op.sourceSize >= 0 && fi.size() != op.sourceSize) {
        *err = QStringLiteral("File size has changed (%1 bytes when planned, now %2 bytes)")
                   .arg(op.sourceSize).arg(fi.size());
        return false;
    }
    const qint64 nowMtime = fi.lastModified().toMSecsSinceEpoch();
    if (op.sourceMtimeMs > 0 && nowMtime != op.sourceMtimeMs) {
        if (op.sourceHash.size() == 32) {
            bool ok = false;
            const QByteArray h = dedup::fileSHA256(op.source, &ok);
            if (!ok || h != op.sourceHash) {
                *err = QStringLiteral("The content of the file has changed (the modification time and content are inconsistent with the plan)");
                return false;
            }
            // Only the timestamp has been touched and the content is consistent -> continue
        } else {
            *err = QStringLiteral("The file modification time has changed (%1 when planned, now %2)")
                       .arg(op.sourceMtimeMs).arg(nowMtime);
            return false;
        }
    }
    return true;
}

/*
 * Move files from from to to.
 *
 * Same volume: Priority QFile::rename (atomic, zero copy).
 * When rename fails (occupied/across volume mount points/path is too long, etc.), it does not report an error directly, but returns to
 * The security process of "copy + verification + source deletion" - the key is [never delete the source before the target copy is verified successfully].
 */
bool moveFileSafely(const QString &from, const QString &to,
                    QString *err, QStringList *notes, bool *usedCopyFallback = nullptr)
{
    if (usedCopyFallback) *usedCopyFallback = false;
    if (normKey(from) == normKey(to)) return true;

    if (!QFile::exists(from)) {
        *err = QStringLiteral("Source file does not exist: %1").arg(from);
        return false;
    }

    const QString toDir = QFileInfo(to).absolutePath();
    if (!QDir().mkpath(toDir)) {
        *err = QStringLiteral("Unable to create target directory: %1").arg(toDir);
        return false;
    }
    if (QFileInfo::exists(to)) {
        *err = QStringLiteral("The target already exists and overwrite is refused: %1").arg(to);
        return false;
    }

    if (volumeKeyOf(from) == volumeKeyOf(to) && QFile::rename(from, to))
        return true;

    /* ---- Secure copy path (across volumes / rename failed) ---- */
    if (usedCopyFallback) *usedCopyFallback = true;
    const QString tmp = to + QStringLiteral(".importdedupe.tmp");
    if (QFileInfo::exists(tmp) && !QFile::remove(tmp)) {
        *err = QStringLiteral("Unable to clean up remaining temporary files: %1").arg(tmp);
        return false;
    }

    {
        QFile in(from), out(tmp);
        if (!in.open(QIODevice::ReadOnly)) {
            *err = QStringLiteral("Unable to read source file: %1 (%2)").arg(from, in.errorString());
            return false;
        }
        if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            *err = QStringLiteral("Unable to create temporary file: %1 (%2)").arg(tmp, out.errorString());
            return false;
        }
        constexpr qint64 kChunk = 4 << 20;
        while (!in.atEnd()) {
            const QByteArray buf = in.read(kChunk);
            if (buf.isEmpty()) break;
            if (out.write(buf) != buf.size()) {
                *err = QStringLiteral("Failed to write temporary file (insufficient disk space?): %1 (%2)")
                           .arg(tmp, out.errorString());
                out.close();
                QFile::remove(tmp);
                return false;
            }
        }
        out.flush();
        out.close();
        in.close();
        if (in.error() != QFileDevice::NoError) {
            *err = QStringLiteral("Error reading source file: %1 (%2)").arg(from, in.errorString());
            QFile::remove(tmp);
            return false;
        }
    }

    // Verification: size + content hash must be consistent before source deletion is allowed
    {
        QFileInfo tf(tmp), sf(from);
        if (tf.size() != sf.size()) {
            *err = QStringLiteral("Copy verification failed (size inconsistent): %1").arg(tmp);
            QFile::remove(tmp);
            return false;
        }
    }
    {
        bool ok1 = false, ok2 = false;
        const QByteArray h1 = dedup::fileSHA256(from, &ok1);
        const QByteArray h2 = dedup::fileSHA256(tmp, &ok2);
        if (!ok1 || !ok2 || h1 != h2) {
            *err = QStringLiteral("Copy verification failed (content is inconsistent): %1").arg(tmp);
            QFile::remove(tmp);
            return false;
        }
    }

    if (!QFile::rename(tmp, to)) {
        *err = QStringLiteral("Failed to rename temporary file to final destination: %1 -> %2").arg(tmp, to);
        QFile::remove(tmp);
        return false;
    }

    if (!QFile::remove(from)) {
        // The target copy has been built and verified, and the data is safe; the source has not been deleted, only a copy remains.
        if (notes) {
            *notes << QStringLiteral("The target copy is ready but the source file failed to be deleted, please handle it manually: %1").arg(from);
        }
    }
    return true;
}

/* ==================================================================
 * JSONL operation log (plan + execution status of each operation)
 * ================================================================== */

class PlanLogWriter
{
public:
    bool open(const QString &path, QString *err)
    {
        QDir().mkpath(QFileInfo(path).absolutePath());
        m_file.setFileName(path);
        if (!m_file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
            if (err) *err = m_file.errorString();
            return false;
        }
        m_open = true;
        return true;
    }

    void writeLine(const QJsonObject &obj)
    {
        if (!m_open) return;
        const QByteArray line = QJsonDocument(obj).toJson(QJsonDocument::Compact) + "\n";
        m_file.write(line);
        m_file.flush();
    }

    void close() { if (m_open) { m_file.close(); m_open = false; } }

private:
    QFile m_file;
    bool  m_open = false;
};

/*
 * Execute the entire plan. Returns (number of successes, number of skips, number of failures).
 * A single failure does not affect other independent operations - record one by one and continue one by one.
 */
void executeOps(const QVector<FileOp> &ops,
                PlanLogWriter &planLog,
                int &okCount, int &skipCount, int &failCount,
                const std::function<void(const QString &, Level)> &log)
{
    okCount = skipCount = failCount = 0;

    /* All paths used by sources in the plan (used to determine whether "the target is occupied temporarily") */
    QSet<QString> planSources;
    for (const FileOp &op : ops) planSources.insert(normKey(op.source));
    QSet<QString> vacated;

    auto record = [&](int index, const FileOp &op, const QString &status,
                      const QString &detail) {
        QJsonObject o;
        o.insert(QStringLiteral("type"), QStringLiteral("result"));
        o.insert(QStringLiteral("i"), index);
        o.insert(QStringLiteral("kind"),
                 op.kind == FileOp::Kind::Trash ? QStringLiteral("trash") : QStringLiteral("move"));
        o.insert(QStringLiteral("source"), op.source);
        o.insert(QStringLiteral("target"), op.target);
        o.insert(QStringLiteral("status"), status);
        o.insert(QStringLiteral("detail"), detail);
        o.insert(QStringLiteral("time"), tsStr());
        planLog.writeLine(o);
    };

    /* ---------- Step one: Recycle bin (free up the space first) ---------- */
    for (int i = 0; i < ops.size(); ++i) {
        const FileOp &op = ops[i];
        if (op.kind != FileOp::Kind::Trash) continue;

        QString err;
        if (!verifySourceUnchanged(op, &err)) {
            ++skipCount;
            record(i, op, QStringLiteral("skipped"), err);
            log(QStringLiteral("[Execute] Skip (security check failed) %1 | Reason: %2 | Original plan: %3")
                    .arg(op.source, err, op.reason), Level::Error);
            continue;
        }

        if (dedupenv::moveToTrash(op.source)) {
            ++okCount;
            vacated.insert(normKey(op.source));
            record(i, op, QStringLiteral("ok"), QStringLiteral("Moved to system recycle bin"));
            log(QStringLiteral("[Execute] Moved to system recycle bin: %1 | %2")
                    .arg(op.source, op.reason), Level::Detail);
        } else {
            ++failCount;
            record(i, op, QStringLiteral("failed"),
                   QStringLiteral("System Recycle Bin operation failed (not degraded to permanent deletion)"));
            log(QStringLiteral("[Execute] Recycle bin operation failed, source file remains intact: %1 | Reason: %2")
                    .arg(op.source, op.reason), Level::Error);
        }
    }

    /* ---------- Step 2: Move (need to wait for one round of delay when the target position is airborne) ---------- */
    QVector<int> pending;
    for (int i = 0; i < ops.size(); ++i)
        if (ops[i].kind == FileOp::Kind::Move) pending.push_back(i);

    auto doMove = [&](int index, FileOp op, bool allowResuffix) -> bool {
        QString err;
        QStringList notes;
        bool usedCopyFallback = false;
        if (!verifySourceUnchanged(op, &err)) {
            ++skipCount;
            record(index, op, QStringLiteral("skipped"), err);
            log(QStringLiteral("[Execute] Skip (security check failed) %1 | Reason: %2 | Original plan target: %3")
                    .arg(op.source, err, op.target), Level::Error);
            return true;   // This item has been processed (skip), continue with others
        }

        if (QFileInfo::exists(op.target)) {
            if (allowResuffix) {
                // Conflicts discovered during execution (not accounted for during planning): add _num suffix as required
                QString cand;
                int n = 1;
                do { cand = withSuffixNumber(op.target, n++); }
                while (QFileInfo::exists(cand));
                log(QStringLiteral("[Execution] Target occupied after planning, use safe alternative name instead: source=%1 | original target=%2 | adopted=%3")
                        .arg(op.source, op.target, cand), Level::Warning);
                op.target = cand;
            } else {
                return false;   // Hand it over to the next round (waiting for the placeholder files to be moved away)
            }
        }

        if (moveFileSafely(op.source, op.target, &err, &notes, &usedCopyFallback)) {
            ++okCount;
            vacated.insert(normKey(op.source));
            record(index, op, QStringLiteral("ok"),
                   usedCopyFallback ? QStringLiteral("Moved (across volumes: copy + delete source file after verification)")
                                    : QStringLiteral("Moved"));
            log(QStringLiteral("[Execute] Moved: %1 -> %2 | %3%4")
                    .arg(op.source, op.target, op.reason,
                         usedCopyFallback
                             ? QStringLiteral("[Cross-volume: Copy and verify first, confirm the target is complete before deleting the source]")
                             : QString()),
                Level::Detail);
            for (const QString &nt : std::as_const(notes))
                log(QStringLiteral("[Execute] %1").arg(nt), Level::Warning);
        } else {
            ++failCount;
            record(index, op, QStringLiteral("failed"), err);
            log(QStringLiteral("[Execution] Move failed, source file remains as is: %1 -> %2 | Reason: %3")
                    .arg(op.source, op.target, err), Level::Error);
        }
        return true;
    };

    for (int round = 0; !pending.isEmpty(); ++round) {
        QVector<int> stillPending;
        bool progress = false;

        for (int index : std::as_const(pending)) {
            const FileOp &op = ops[index];

            // There is also a document that says "sooner or later this plan will be moved" on the target: wait for it to go first
            const QString tKey = normKey(op.target);
            if (QFileInfo::exists(op.target)
                && planSources.contains(tKey) && !vacated.contains(tKey)) {
                stillPending.push_back(index);
                continue;
            }

            if (doMove(index, op, /*allowResuffix=*/round > 0))
                progress = true;
            else
                stillPending.push_back(index);
        }

        if (!progress && !stillPending.isEmpty()) {
            // Waiting for each other (theoretically it will not happen): finally get the bottom of things, allow changing the suffix, and avoid an infinite loop
            for (int index : std::as_const(stillPending))
                doMove(index, ops[index], /*allowResuffix=*/true);
            pending.clear();
            break;
        }
        pending = stillPending;
    }
}

} // namespace

/* ==================================================================
 *                       ImportDedupeSession
 * ================================================================== */

namespace importdedupe {

ImportDedupeSession::ImportDedupeSession(QObject *parent)
    : QObject(parent)
{
}

ImportDedupeSession::~ImportDedupeSession()
{
    /*
     * When exiting:
     * - Let the background thread see the cancellation mark as soon as possible and end it (join guarantees that no more threads will touch this object);
     * - Remove the window closing hook on the window - it captures this, and this object cannot be called again after it is gone;
     * - Definitely do not execute the plan here: the user has not "closed the window to confirm", and the log window may have been destroyed first,
     * Silently modifying the disk is much more dangerous than "doing nothing".
     */
    m_cancel.store(true);
    joinThreads();
    if (m_window) m_window->setImportCloseHandler(nullptr);
}

void ImportDedupeSession::joinThreads()
{
    if (m_scanThread.joinable()) m_scanThread.join();
    if (m_execThread.joinable()) m_execThread.join();
}

void ImportDedupeSession::log(const QString &line, Level level)
{
    /*
     * Place the order first and then send the signal: the signal is queued for delivery, in case the receiver (UI) is stuck elsewhere,
     * At least you can see "what step you've taken" in the text log.
     */
    writeSessionLog(line);
    emit logMessage(line, static_cast<int>(level));
}

void ImportDedupeSession::openSessionLog()
{
    const QString base = ::dedupenv::logDir();
    if (base.isEmpty()) {
        m_sessionLogPath.clear();
        return;
    }

    const QString dir = base + QStringLiteral("/import_dedupe");
    if (!QDir().mkpath(dir)) {
        m_sessionLogPath.clear();
        return;
    }

    /*
     * The file name contains milliseconds: even if you click twice in the same second, they will not overwrite each other (when troubleshooting the stuck, the two logs are mixed together.
     * together is worse than no logs).
     */
    m_sessionLogPath = dir + QStringLiteral("/import_")
                       + QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss_zzz")
                       + QStringLiteral(".log");

    std::lock_guard<std::mutex> lk(m_sessionLogMutex);
    QFile f(m_sessionLogPath);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
        m_sessionLogPath.clear();
        return;
    }
    f.write("gallery_info import-dedupe session log\n");
}

void ImportDedupeSession::writeSessionLog(const QString &line)
{
    if (m_sessionLogPath.isEmpty())
        return;

    std::lock_guard<std::mutex> lk(m_sessionLogMutex);
    if (m_sessionLogPath.isEmpty())
        return;

    QFile f(m_sessionLogPath);
    if (!f.open(QIODevice::Append | QIODevice::Text))
        return;
    const QByteArray bytes = (QDateTime::currentDateTime().toString("HH:mm:ss.zzz ")
                              + line + QLatin1Char('\n')).toUtf8();
    f.write(bytes);
    f.flush();   // When stuck, the process may be forcibly killed without buffering.
}

void ImportDedupeSession::hopToUi(const std::function<void()> &fn)
{
    QMetaObject::invokeMethod(this, [fn]() { fn(); }, Qt::QueuedConnection);
}

QString ImportDedupeSession::naturalKey(const QString &text)
{
    /*
     * Same semantics as natural_key of dedupe_move_to_trash.py:
     * Cut the string into "numeric field / non-numeric field", and compare the numbers by numerical value (so a2 < a10),
     * The numerical field at the same position is ranked in front of the text field ((0,int) / (1,str) corresponding to Python).
     *
     * Implementation: The number field is filled with zeros to a fixed width, and the whole is assembled into a string that can be compared in lexicographic order——
     * '0' + number and '1' + text, the prefix character guarantees "number first".
     * In this way, the sorting is certain and reproducible, and there is no need to actually build a comparison tree.
     */
    static const QRegularExpression re(QStringLiteral("(\\d+)"));
    QString key;
    int last = 0;
    auto it = re.globalMatch(text);
    while (it.hasNext()) {
        const QRegularExpressionMatch m = it.next();
        const int pos = m.capturedStart();
        if (pos > last)
            key += QLatin1Char('1') + text.mid(last, pos - last).toLower();
        key += QLatin1Char('0') + m.captured(1).rightJustified(20, QLatin1Char('0'));
        last = m.capturedEnd();
    }
    if (last < text.size())
        key += QLatin1Char('1') + text.mid(last).toLower();
    return key;
}

QString ImportDedupeSession::notInATargetPath(const QString &bFilePath, const QString &rootB)
{
    const QFileInfo fi(bFilePath);
    if (pathHasComponent(fi.absolutePath(), QStringLiteral("not_in_a")))
        return fi.absoluteFilePath();       // Already in not_in_a: no longer nested

    /*
     * Put them uniformly into <B root>/not_in_a/<path relative to B root> instead of creating one nearby.
     *
     * All "B exclusive" files are concentrated under one not_in_a of the B root, and retained relative to the B root
     * path instead of creating one not_in_a in each subdirectory; this will facilitate the overall import and will not lose
     * Original directory structure information.
     */
    const QString root = QDir::cleanPath(QDir::toNativeSeparators(rootB));
    if (root.isEmpty() || !QDir(root).exists())
        return fi.absoluteFilePath();

    QString rel = QDir(root).relativeFilePath(fi.absoluteFilePath());
    rel.replace('\\', '/');
    if (rel.isEmpty() || rel == QLatin1String(".")
        || rel.startsWith(QLatin1String("../"))) {
        // Not under the B root (theoretically it won't happen): keep it where it is, don't move it to an inexplicable place
        return fi.absoluteFilePath();
    }

    return QDir(root).filePath(QStringLiteral("not_in_a/") + rel);
}

void ImportDedupeSession::start(const QString &rootA, const QString &rootB,
                                ImageDeduplicateWindow *window)
{
    /*
     * The last session may have been a "dead session" (the background thread has exited long ago / the window is no longer in its hands),
     * But m_phase is still hanging on non-Idle. Self-test and reset first, otherwise the user will always see
     * "The last import and sorting has not ended yet", and there is no task in the window - the only option is to restart the program.
     */
    if (recoverStaleSession())
        log(QStringLiteral("It was detected that no background thread/window was advancing in the last import and sorting, and it has been automatically reset."),
            Level::Warning);

    if (isActive()) {
        log(QStringLiteral("There is already an import and sorting task in progress, please wait for it to finish and try again."), Level::Warning);
        return;
    }

    openSessionLog();

    m_rootA = QDir::cleanPath(QDir::toNativeSeparators(rootA));
    m_rootB = QDir::cleanPath(QDir::toNativeSeparators(rootB));
    m_window = window;

    m_cancel.store(false);
    m_scanResultPending.store(false);
    m_windowSessionSerial = 0;
    m_lastMoves.store(0);
    m_lastTrashes.store(0);
    m_lastOk.store(0);
    m_lastSkipped.store(0);
    m_lastFailed.store(0);
    m_lastPlanLogPath.clear();

    auto data = std::make_shared<SessionData>();
    data->rootA = m_rootA;
    data->rootB = m_rootB;
    data->rootALower = normKey(m_rootA);
    data->rootBLower = normKey(m_rootB);
    m_data = data;

    m_phase = Phase::Scanning;
    log(QStringLiteral("==== Import and sorting begins ===="), Level::Info);
    log(QStringLiteral("Path A (structural basis) = %1").arg(m_rootA), Level::Info);
    log(QStringLiteral("Path B (source/organization target) = %1").arg(m_rootB), Level::Info);
    if (!m_sessionLogPath.isEmpty())
        log(QStringLiteral("Session log: %1").arg(QDir::toNativeSeparators(m_sessionLogPath)),
            Level::Detail);
    startScan();
}

/* ---------------- Phase One ---------------- */

void ImportDedupeSession::startScan()
{
    joinThreads();
    auto data = m_data;

    /*
     * Set "survival" first and then start the thread.
     *
     * On the other hand, there is a very small window between the return of the std::thread construct and the actual start of execution of the thread.
     * During this period, m_scanRunning or false - if the user happens to click import and sort again,
     * recoverStaleSession() will misjudge "just started" as a dead session. The window is extremely small, but the price is
     * It's not worth the gamble if a running scan is pinched off.
     */
    m_scanRunning.store(true, std::memory_order_relaxed);
    try {
        m_scanThread = std::thread([this, data]() {
            /* Exit reset (normal return/abnormal expansion will lead to destruction), see recoverStaleSession() */
            struct ClearOnExit {
                std::atomic<bool> &flag;
                explicit ClearOnExit(std::atomic<bool> &f) : flag(f) {}
                ~ClearOnExit() { flag.store(false); }
            } running(m_scanRunning);
            scanThreadMain(data);
        });
    } catch (...) {
        m_scanRunning.store(false);
        throw;
    }
}

void ImportDedupeSession::abortScanOnUi()
{
    hopToUi([this]() {
        if (m_phase != Phase::Scanning)
            return;                       // Already accepted by abortSession / finishSession
        log(QStringLiteral("[Phase 1] The scan is canceled and the import is completed."), Level::Warning);
        finishSession(false, QStringLiteral("Binary scan canceled"));
    });
}

void ImportDedupeSession::scanThreadMain(std::shared_ptr<SessionData> data)
{
    auto logFn = [this](const QString &line, Level lv) { log(line, lv); };

    try {
        auto res = std::make_shared<ScanResult>();
        res->rootA = data->rootA;
        res->rootB = data->rootB;

        collectRootFiles(data->rootA, true, *res, logFn, m_cancel);
        if (m_cancel.load()) { abortScanOnUi(); return; }
        collectRootFiles(data->rootB, false, *res, logFn, m_cancel);
        if (m_cancel.load()) { abortScanOnUi(); return; }

        buildHashGroups(*res, logFn, m_cancel);
        if (m_cancel.load()) { abortScanOnUi(); return; }

        const int nA = static_cast<int>(std::count_if(
            res->files.cbegin(), res->files.cend(),
            [](const ScannedFile &f) { return f.fromA; }));

        /* Phase 1 grouping rules -> Operation + Disposition */
        QVector<FileOp> ops;
        QVector<Disp> disp(res->files.size(), Disp::Unhandled);
        planBinaryPhase(*res, ops, disp, logFn);
        if (m_cancel.load()) { abortScanOnUi(); return; }

        /*
         * Self-check ("Is the same hash copy missing" in requirement 7.2): A group with the same content
         * Only one entity is allowed to be left in the end - except for those that go into the recycle bin, the rest of the members are disposed of
         * (Keep in A / Move to target / Already in target) means that one copy will be left.
         * If the number is not 1, it means that the rule calculation is wrong and must be reported (but it is not changed manually, it is left to the user's judgment).
         */
        for (const QVector<int> &g : std::as_const(res->groups)) {
            int survivors = 0;
            for (int idx : g)
                if (disp[idx] != Disp::Trash) ++survivors;
            if (survivors != 1) {
                QStringList paths;
                for (int idx : g) paths << res->files[idx].abs;
                logFn(QStringLiteral("[Self-check] The same hash group %1 will eventually leave %2 entities (should be 1): %3")
                          .arg(QString::fromLatin1(res->files[g.first()].hash.left(8).toHex()))
                          .arg(survivors)
                          .arg(paths.join(QStringLiteral(" | "))),
                      Level::Error);
            }
        }

        /* Visual comparison candidates: files that have been scheduled in stage one no longer enter the window */
        QSet<QString> excluded;
        for (int i = 0; i < res->files.size(); ++i) {
            if (disp[i] == Disp::Trash || disp[i] == Disp::MoveToTarget
                || disp[i] == Disp::InPlaceAtTarget) {
                excluded.insert(normKey(res->files[i].abs));
            }
        }

        QStringList candA, candB;
        for (int i = 0; i < res->files.size(); ++i) {
            if (excluded.contains(normKey(res->files[i].abs))) continue;
            if (!isImageFile(res->files[i].abs)) continue;      // Non-pictures do not participate in visual comparisons
            (res->files[i].fromA ? candA : candB) << res->files[i].abs;
        }

        logFn(QStringLiteral("[Phase 1] Binary phase arrangement: planned operation %1;"
                             "Pictures that require manual comparison: A=%2 pictures / B=%3 pictures")
                  .arg(ops.size()).arg(candA.size()).arg(candB.size()),
              Level::Info);
        logFn(QStringLiteral("[Phase 1] A has a total of %1 files, B has a total of %2 files (skip the symbolic links %3,"
                             "Quarantine directory %4, feature cache %5, read failure %6)")
                  .arg(nA).arg(res->files.size() - nA)
                  .arg(res->skippedSymlinks).arg(res->skippedQuarantine)
                  .arg(res->skippedCacheFiles).arg(res->hashFailures),
              Level::Detail);

        data->scan        = res;
        data->binaryOps   = ops;
        data->disp        = disp;
        data->excludedLower = excluded;
        data->candidateA  = candA;
        data->candidateB  = candB;

        m_scanResultPending.store(true, std::memory_order_relaxed);
        hopToUi([this, data]() { onScanFinished(data); });
    } catch (const std::exception &e) {
        log(QStringLiteral("[Phase 1] An exception occurred during scanning: %1").arg(QString::fromUtf8(e.what())),
            Level::Error);
        hopToUi([this]() {
            finishSession(false, QStringLiteral("Binary scan failed (Exception)"));
        });
    } catch (...) {
        log(QStringLiteral("[Phase 1] An unknown exception occurred during scanning"), Level::Error);
        hopToUi([this]() {
            finishSession(false, QStringLiteral("Binary scan failed (unknown exception)"));
        });
    }
}

void ImportDedupeSession::onScanFinished(std::shared_ptr<SessionData> data)
{
    /* The result has been sent to UI, and the self-test no longer needs to regard it as "delivering" */
    m_scanResultPending.store(false, std::memory_order_relaxed);
    if (m_cancel.load()) return;
    /*
     * The session may have been reset by self-test/abandonment (phase is no longer Scanning).
     * At this time, scan turns out to have no owner. If you continue to go down, the window will open inexplicably.
     */
    if (m_phase != Phase::Scanning) return;

    /*
     * The results of Phase 1 are already out. There is no need to open a window to disturb the user when the visual comparison candidates are empty.
     * (Everything has been arranged by the binary stage), execute the plan directly.
     *
     * Note that it must be [or] instead of [and]:
     * In the window, the internal of two groups of A/B are both None (no comparison within the group), and only the cross-group pair of A<->B will be created.
     * So as long as one side of the candidate is empty, no pair can be created - the window will scan the two root directories,
     * Count all pHash/dHash/ORB of all candidate images on the other side, and then display 0 pairs.
     *
     * Actual example: All 86 pictures in A are binary consistent with B (A is fully entered into the recycle bin, candA=0),
     * There are also a batch of pictures on the B side that are "not in A" (candB=several) -> The old condition is judged as "need to compare" ->
     * The window recalculates the entire set of features of the B graph, and not a single decision is used.
     */
    const bool noPairPossible = data->candidateA.isEmpty() || data->candidateB.isEmpty();

    if (!m_window || noPairPossible) {
        if (!m_window && !noPairPossible) {
            log(QStringLiteral("ImageDeduplicateWindow is not ready and cannot be compared manually;"
                               "This time only the binary stage finishing plan will be implemented."), Level::Warning);
        } else if (!noPairPossible) {
            log(QStringLiteral("[Phase 2] There are no pictures that require manual comparison, and the organization plan will be executed directly"), Level::Info);
        } else {
            log(QStringLiteral("[Phase 2] No manual comparison is required (A=%1 sheets / B=%2 sheets,"
                               "Only one side has candidates, no cross-group pair can be created), and the finishing plan is executed directly")
                    .arg(data->candidateA.size()).arg(data->candidateB.size()),
                Level::Info);
        }
        executeOnly();
        return;
    }

    openWindowForUser(data);
}

void ImportDedupeSession::openWindowForUser(std::shared_ptr<SessionData> data)
{
    m_phase = Phase::AwaitingUser;

    /*
     * The window is a stack object created in main() and may be destroyed before this session (the stack expansion sequence of main).
     * Use the destroyed signal to make the pointer empty, and all subsequent uses of m_window will be empty first.
     */
    ImageDeduplicateWindow *win = m_window;
    connect(win, &QObject::destroyed, this, [this]() { m_window = nullptr; });

    // Window closed = The judgment of this session ends here -> End and execute the plan
    // (Disconnect any connections that may have been left in the previous session first to avoid receiving multiple notifications when a window has multiple sessions)
    disconnect(win, &ImageDeduplicateWindow::importSessionClosed, this, nullptr);
    connect(win, &ImageDeduplicateWindow::importSessionClosed, this,
            [this]() { onWindowClosed(true); });

    // I chose "Abandon" in the window-closing query: abandon the plan and not execute any of it.
    disconnect(win, &ImageDeduplicateWindow::importSessionAborted, this, nullptr);
    connect(win, &ImageDeduplicateWindow::importSessionAborted, this,
            [this]() { abortSession(); });

    /*
     * Close the window and confirm: three options.
     * - Execution sorting: execute according to the current results (including binary stage);
     * - Continue comparison: stay in the window;
     * - Abandon this cleanup: nothing is executed, the disk remains as is - including the binary stage that has been determined to be
     * Those files with "identical contents". They are also just Trash/Move entries in the plan,
     * Real disk operations are always run only after closing the window.
     */
    m_window->setImportCloseHandler([this]() -> ImageDeduplicateWindow::ImportCloseResult {
        using Result = ImageDeduplicateWindow::ImportCloseResult;

        // Unattended/test: don’t ask, just follow the preset
        switch (static_cast<ClosePrompt>(m_closePrompt.load())) {
        case ClosePrompt::Execute: return Result::Execute;
        case ClosePrompt::Abort:   return Result::AbortSession;
        case ClosePrompt::Ask:     break;
        }

        QMessageBox box(m_window);
        box.setWindowTitle(QStringLiteral("Import and organize"));
        box.setIcon(QMessageBox::Question);
        box.setText(QStringLiteral("How to deal with this arrangement after closing the window?"));
        box.setInformativeText(QStringLiteral(
            "Execute finishing:\n"
            "- The results of the binary stage and manual judgment will take effect immediately \n"
            "- Unprocessed pictures are treated as \"not matched\" (A stays in A; B moves into not_in_a) \n"
            "- All deletions will be moved to the system recycle bin and \n\n will not be permanently deleted."
            "Give up this arrangement:\n"
            "- Not a single file operation is executed (binary duplication on the A side and not_in_a movement on the B side are canceled) \n"
            "- The disk remains in its current state, and the judgments in the window are discarded."));
        QPushButton *go = box.addButton(QStringLiteral("Perform decluttering"), QMessageBox::AcceptRole);
        QPushButton *abort = box.addButton(QStringLiteral("Give up this arrangement"),
                                           QMessageBox::DestructiveRole);
        box.addButton(QStringLiteral("Continue to compare"), QMessageBox::RejectRole);
        box.setDefaultButton(go);
        box.exec();

        if (box.clickedButton() == go)    return Result::Execute;
        if (box.clickedButton() == abort) return Result::AbortSession;
        return Result::KeepOpen;
    });

    // Candidate directory: Only scan this section, and use exclusion predicates to exclude files that have been arranged in stage one.
    struct ImportFolderOption {
        QString folder;
        QString regexFilter;
        int     internal = 0;      // InternalDedup::None: does not compare within the same directory (only compares A-B across roots)
        bool    cache    = false;
        bool    reuseCache = false;
        std::function<bool(const QString &)> fileFilter;
    };

    QSet<QString> excluded = data->excludedLower;
    QVector<ImportFolderOption> folders;
    ImportFolderOption fa;
    fa.folder = data->rootA;
    fa.internal = 0;
    /*
     * Read cache + write cache.
     *
     * Read: There are usually image_features.tscch (ordinary deduplication, "cache" and "image") in these two root directories.
     * features" button, half-selected to remove duplicates will be written), pHash/dHash/ORB inside is all ready-made.
     * If you don’t read it, the window will completely decode all the pictures in the candidate directory every time——
     * The actual measurement of 20 ordinary jpg is 8.5s versus 15ms.
     *
     * Write: The calculated features need to be saved, otherwise they will have to be decoded again next time. scanFolders reliable
     * SHA-256 Match the old path of the lost record with the new file. After the file is moved, the characteristics will be recorded accordingly.
     * Move to a new location (see "Shift Multiplexing"). The write back is mergeOnly (this trip contains fileFilter, which only covers
     * Candidate subset), other people's records will not be eliminated.
     */
    fa.cache = true;
    fa.reuseCache = true;
    fa.fileFilter = [excluded](const QString &p) { return excluded.contains(normKey(p)); };
    folders.push_back(fa);

    ImportFolderOption fb = fa;
    fb.folder = data->rootB;
    folders.push_back(fb);

    /*
     * Write "Which two copies of tscch will be used" into the log.
     *
     * This link is most easily misunderstood as "import and sort without touching the cache": in fact, the window scan is
     * DedupWorker::scanFolders, as long as cache/reuseCache is true, it will be read and calculated.
     * Write back to the nearest location (mergeOnly, only covering this candidate subset).
     *
     * But "nearby" does not mean "in this directory": scanFolders is on useNestedCaches,
     * It will look up the existing tscch from this directory and merge the records into it - so
     * When scanning <B>/fanbox free, if <B> already has a copy of image_features.tscch,
     * The new record will be written into the <B> share, and no new file will pop up in fanbox free.
     * When checking, please look at the path given by these two lines and the actual location of "The upper layer already has cache".
     */
    log(QStringLiteral("[Phase 2] Feature cache (read + write): %1 | %2"
                       "(When scanning, it will look up for the existing tscch and merge it into it."
                       "So new files may not appear in the subdirectory)")
            .arg(QDir::toNativeSeparators(cacheio::cacheFilePathForFolder(data->rootA)),
                 QDir::toNativeSeparators(cacheio::cacheFilePathForFolder(data->rootB))),
        Level::Info);

    log(QStringLiteral("[Phase 2] Submit A=%1 pictures / B=%2 pictures to be compared to the duplicate window"
                       "(Files confirmed in the binary stage are not included in the visual comparison)")
            .arg(data->candidateA.size()).arg(data->candidateB.size()),
        Level::Info);

    /*
     * The window may be occupied by another session (clear file / remove cover / normal deduplication) ->
     * The tasks assigned to the window are queued and automatically started after the current task ends.
     */
    ImageDeduplicateWindow *w = m_window;
    /* The task has not been started yet: serial=0 means "the window acknowledgment has not been received yet", see importSessionStarted */
    m_windowSessionSerial = 0;

    /*
     * Key: The session proxy window actively broadcasts in beginLoad and no longer relies on lambda.
     * "load Read it again". lambda may not be able to go to that row due to queuing/exception.
     * Once a record is missed here, the window closing callback will always ignore the window closing signal (actual measurement locks the import arrangement).
     */
    disconnect(w, &ImageDeduplicateWindow::importSessionStarted, this, nullptr);
    connect(w, &ImageDeduplicateWindow::importSessionStarted, this,
            [this](quint64 serial) {
                m_windowSessionSerial = serial;
                log(QStringLiteral("[Phase 2] The deduplication window has started this session (serial=%1)").arg(serial),
                    Level::Detail);
            });

    const QString label = QStringLiteral("Import and organize: %1 ↔ %2")
                              .arg(QFileInfo(data->rootA).fileName(),
                                   QFileInfo(data->rootB).fileName());
    w->enqueueSession(label, [this, w, folders]() {
        w->loadImportSession(folders);
        /*
         * The window may have been minimized by the user; calling show() on a
         * minimized window does not restore it, so "task started" would be
         * invisible on the desktop and the user would think the program is
         * stuck. Restore and bring it to the front explicitly.
         */
        w->showNormal();
        w->raise();
        w->activateWindow();
    });
}

void ImportDedupeSession::onWindowClosed(bool takeDecisionsFromWindow)
{
    if (m_phase != Phase::AwaitingUser) return;

    /*
     * The following two "session generation" checks are only meaningful for paths [where the decision is to be taken from the window].
     *
     * executeOnly() (no pictures require manual comparison) directly adjust onWindowClosed (false), at this time
     * If the window does not have load, serial must be 0. Therefore, the session generation check is placed in the decision path, otherwise
     * The path with "no visual candidate" will be stuck at AwaitingUser. If you click Import and Organize again, it will report that the last time has not been completed.
     */
    if (takeDecisionsFromWindow) {
        /*
         * No window acknowledgment was received (serial=0) but the window closing signal was received.
         *
         * Common and normal situation: This import is still queued in the window queue (the previous session was
         * remove cover/clear file, this signal will also be sent when they are turned off). At this time [cannot]
         * Take this signal as your own closure - the judgment is not ours at all.
         *
         * When there is a real problem, recoverStaleSession() will take care of it: you will find out next time you click "Import and Organize"
         * phase is still waiting for the user and the window is idle, restart after reset. There is only one log left here,
         * No documentation decisions are made.
         */
        if (m_windowSessionSerial == 0) {
            log(QStringLiteral("[Phase 2] The window closing signal is received, but the window session has not been registered for this import."
                               "(The task may still be queued), ignore it for now"),
                Level::Detail);
            return;
        }

        /*
         * Three slots for common listening importSessionClosed (clear file / remove cover / import and sorting),
         * And windows are the only long-lived objects. sessionSerial does not match = window was blocked while waiting
         * Another conversation load passed, importPairResults() contains other people’s judgment——
         * Taking it to planDecisionPhase will treat a completely unrelated path as the decision for this cleanup.
         * It only exits the waiting state and does not produce any operations.
         */
        if (m_window && m_window->sessionSerial() != m_windowSessionSerial) {
            log(QStringLiteral("[Phase 2] The comparison window has been taken over by other sessions, and this manual judgment has been abandoned."),
                Level::Warning);
            m_phase = Phase::Idle;
            m_data.reset();
            m_windowSessionSerial = 0;
            return;
        }
    }

    std::shared_ptr<SessionData> data = m_data;
    if (!data) return;

    // 1) Take a snapshot of the user's judgment in the window
    if (m_window && takeDecisionsFromWindow) {
        const QVector<ImageDeduplicateWindow::ImportPairResult> results =
            m_window->importPairResults();
        data->decisions.clear();
        data->decisions.reserve(results.size());
        for (const auto &r : std::as_const(results)) {
            PairDecision d;
            d.pathA = r.pathA;
            d.pathB = r.pathB;
            d.state = r.state;
            d.seq   = r.decisionSeq;
            d.removedMask = r.removedMask;
            data->decisions.push_back(d);
        }
        if (!m_window->importScanDone()) {
            log(QStringLiteral("[Phase 2] Note: Image scanning is not completed when the window is closed."
                               "No manual judgment is generated; unmatched B files will be entered into not_in_a according to the rules"),
                Level::Warning);
        } else {
            int decided = 0;
            for (const PairDecision &d : std::as_const(data->decisions))
                if (d.state != static_cast<int>(PairState::Pending)) ++decided;
            log(QStringLiteral("[Phase 2] Window closed: A total of %1 pairs of candidates, of which %2 pairs have been processed")
                    .arg(data->decisions.size()).arg(decided),
                Level::Info);
        }

        // The window returns to normal mode: the session is responsible for plan execution and the window no longer participates
        m_window->setImportCloseHandler(nullptr);
        m_window->setFileOpMode(ImageDeduplicateWindow::FileOpMode::Immediate);
    } else if (m_window) {
        log(QStringLiteral("[Phase 2] There are no pictures that require manual comparison this time, and the historical results in the window are not used as a basis for judgment."),
            Level::Detail);
    }

    startExecution(data);
}

void ImportDedupeSession::abortSession()
{
    /*
     * Only at the stage of "waiting for the user to make a decision in the window" can we talk about giving up.
     * The scanning window cannot be opened, and the executing window has been closed. If it comes in at other stages, it will be ignored directly.
     * So as not to leave the running background thread hanging there.
     */
    if (m_phase != Phase::AwaitingUser) return;

    /*
     * There is [nothing] to undo here: the entire session commitment is to "do not move the disk until the window is closed".
     * The so-called "duplicate files" in the binary stage are just plans in data->binaryOps
     * (Trash / Move), the real recycle bin and movement all occur in executeOps() ——
     * Giving up means not entering that function. The not_in_a on the B side moves in the same way.
     *
     * m_cancel is still set: There may be final computation/asynchronous tasks queued during the window closing process.
     * Have them exit immediately and don't read m_data after the session has ended.
     */
    m_cancel.store(true);
    m_data.reset();
    m_phase = Phase::Idle;

    log(QStringLiteral("[Phase 2] The user chooses to give up this import and sorting: not a single file operation is performed."
                       "The disk remains intact (only scanning was done during the binary phase, no files were touched)"),
        Level::Warning);

    emit sessionAborted(QStringLiteral("Import finishing was abandoned: no files were modified"));
}

void ImportDedupeSession::executeOnly()
{
    // There is no visual comparison link: without any manual judgment, proceed directly to execution
    m_phase = Phase::AwaitingUser;
    onWindowClosed(false);
}

/* ---------------- Phase Three ---------------- */

void ImportDedupeSession::startExecution(std::shared_ptr<SessionData> data)
{
    m_phase = Phase::Executing;
    joinThreads();
    /* Same as startScan(): set the thread alive first and then start the thread to avoid "just starting" being misjudged by self-test */
    m_execRunning.store(true, std::memory_order_relaxed);
    try {
        m_execThread = std::thread([this, data]() {
            struct ClearOnExit {
                std::atomic<bool> &flag;
                explicit ClearOnExit(std::atomic<bool> &f) : flag(f) {}
                ~ClearOnExit() { flag.store(false); }
            } running(m_execRunning);
            execThreadMain(data);
        });
    } catch (...) {
        m_execRunning.store(false);
        throw;
    }
}

void ImportDedupeSession::execThreadMain(std::shared_ptr<SessionData> data)
{
    auto logFn = [this](const QString &line, Level lv) { log(line, lv); };

    try {
        const ScanResult &scan = *data->scan;

        // Path -> Subscript (only created here once)
        QHash<QString, int> indexByPath;
        indexByPath.reserve(scan.files.size() * 2);
        for (int i = 0; i < scan.files.size(); ++i)
            indexByPath.insert(normKey(scan.files[i].abs), i);

        QVector<FileOp> ops = data->binaryOps;
        QVector<Disp> disp = data->disp;

        planDecisionPhase(scan, indexByPath, data->decisions, ops, disp, logFn);
        if (m_cancel.load()) return;

        planUnmatchedPhase(scan, ops, disp, logFn);
        if (m_cancel.load()) return;

        /* Add a hash to the operation source that has not yet been hashed (this is needed for "content unchanged" check before execution, and also for conflict judgment) */
        for (FileOp &op : ops) {
            if (op.sourceHash.size() == 32) continue;
            if (op.sourceSize < 0) {
                const QFileInfo fi(op.source);
                if (fi.exists()) { op.sourceSize = fi.size(); op.sourceMtimeMs = fi.lastModified().toMSecsSinceEpoch(); }
            }
            bool ok = false;
            const QByteArray h = dedup::fileSHA256(op.source, &ok);
            if (ok) op.sourceHash = h;
        }
        if (m_cancel.load()) return;

        finalizePlan(scan, ops, logFn);

        int moves = 0, trashes = 0;
        for (const FileOp &op : std::as_const(ops)) {
            if (op.kind == FileOp::Kind::Move) ++moves; else ++trashes;
        }
        m_lastMoves.store(moves);
        m_lastTrashes.store(trashes);

        logFn(QStringLiteral("[Plan] Final operation number: Move %1 items / Recycle Bin %2 items")
                  .arg(moves).arg(trashes),
              Level::Info);

        /* ---- Operation log (JSONL): plan + execution status of each item, which can be checked afterwards ---- */
        PlanLogWriter planLog;
        // User requirements: The log does not write to the C disk, unify M:/Temp/gallery_info
        const QString logBase = ::dedupenv::logDir();
        const QString logDir = logBase.isEmpty() ? QString()
                                                 : logBase + QStringLiteral("/import_dedupe");
        const QString logPath = logDir.isEmpty() ? QString()
                                : logDir + QStringLiteral("/import_dedupe_")
                                      + QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss")
                                      + QStringLiteral(".jsonl");
        QString logErr;
        if (!logPath.isEmpty() && planLog.open(logPath, &logErr)) {
            m_lastPlanLogPath = logPath;
            QJsonObject header;
            header.insert(QStringLiteral("type"), QStringLiteral("plan"));
            header.insert(QStringLiteral("version"), 1);
            header.insert(QStringLiteral("time"), tsStr());
            header.insert(QStringLiteral("rootA"), data->rootA);
            header.insert(QStringLiteral("rootB"), data->rootB);
            header.insert(QStringLiteral("moves"), moves);
            header.insert(QStringLiteral("trashes"), trashes);
            QJsonArray arr;
            for (int i = 0; i < ops.size(); ++i) {
                const FileOp &op = ops[i];
                QJsonObject o;
                o.insert(QStringLiteral("i"), i);
                o.insert(QStringLiteral("kind"),
                         op.kind == FileOp::Kind::Trash ? QStringLiteral("trash")
                                                        : QStringLiteral("move"));
                o.insert(QStringLiteral("source"), op.source);
                o.insert(QStringLiteral("target"), op.target);
                o.insert(QStringLiteral("reason"), op.reason);
                o.insert(QStringLiteral("origin"), op.origin);
                o.insert(QStringLiteral("seq"), op.decisionSeq);
                arr.append(o);
            }
            header.insert(QStringLiteral("ops"), arr);
            planLog.writeLine(header);
            log(QStringLiteral("[Plan] Operation log: %1").arg(logPath), Level::Info);
        } else {
            log(QStringLiteral("[Plan] Unable to write operation log %1: %2").arg(logPath, logErr),
                Level::Warning);
        }

        /* ---- Execute ---- */
        log(QStringLiteral("==== Start cleaning up (all deletions are from the system recycle bin) ===="), Level::Info);
        int ok = 0, skipped = 0, failed = 0;
        executeOps(ops, planLog, ok, skipped, failed, logFn);
        planLog.close();

        m_lastOk.store(ok);
        m_lastSkipped.store(skipped);
        m_lastFailed.store(failed);

        const QString summary =
            QStringLiteral("Import and sorting completed: Operation successful %1 items / skipped %2 items / failed %3 items (move %4, recycle bin %5)")
                .arg(ok).arg(skipped).arg(failed).arg(moves).arg(trashes);

        if (failed > 0 || skipped > 0) {
            log(summary, Level::Error);
        } else {
            log(summary, Level::Good);
        }

        /*
         * Success is reported only if "no one failed or was skipped".
         * Skipping means that the security check of a certain file has not passed (has been modified/missed externally), and the user must know
         * This sorting out is not completely completed - partial failure cannot be called a success.
         */
        const bool allOk = (failed == 0 && skipped == 0);
        hopToUi([this, allOk, summary]() { finishSession(allOk, summary); });
    } catch (const std::exception &e) {
        log(QStringLiteral("[Execution] An exception occurred while executing the plan: %1").arg(QString::fromUtf8(e.what())),
            Level::Error);
        hopToUi([this]() { finishSession(false, QStringLiteral("An exception occurred while executing the plan")); });
    } catch (...) {
        log(QStringLiteral("[Execution] An unknown exception occurred while executing the plan"), Level::Error);
        hopToUi([this]() { finishSession(false, QStringLiteral("An unknown exception occurred while executing the plan")); });
    }
}

void ImportDedupeSession::finishSession(bool ok, const QString &summary)
{
    m_phase = Phase::Idle;
    emit sessionFinished(ok, summary);
}

bool ImportDedupeSession::recoverStaleSession()
{
    if (m_phase == Phase::Idle)
        return false;

    bool stale = false;
    QString why;

    switch (m_phase) {
    case Phase::Scanning:
        if (!m_scanRunning.load(std::memory_order_relaxed)
            && !m_scanResultPending.load(std::memory_order_relaxed)) {
            stale = true;
            why = QStringLiteral("Phase 1 (binary scan) has no threads running.");
        }
        break;

    case Phase::Executing:
        if (!m_execRunning.load(std::memory_order_relaxed)) {
            stale = true;
            why = QStringLiteral("Phase three (execution plan) has no threads running.");
        }
        break;

    case Phase::AwaitingUser: {
        /*
         * Wait for user = Wait for the deduplication window to close. There is only one criterion for judgment: is the window still there?
         * Do the work for this import.
         * · The window is busy (the scan/list imported this time is still there) -> Normal, don’t touch it;
         * · The window is already idle -> it means that it has been closed/changed the session a long time ago and will never come back.
         * (This is the actual measurement: the window is closed after scanning, and the session is still hanging AwaitingUser);
         * · The window was passed by another session load (serial does not match) -> This judgment has been invalidated.
         */
        if (m_window && m_window->sessionActive()) {
            if (m_windowSessionSerial != 0
                && m_window->sessionSerial() != m_windowSessionSerial) {
                stale = true;
                why = QStringLiteral("The deduplication window has been taken over by another session");
            }
        } else {
            stale = true;
            why = QStringLiteral("The deduplication window is no longer in the hands of this import and sorting process.");
        }
        break;
    }

    default:
        break;
    }

    if (!stale)
        return false;

    log(QStringLiteral("[Self-test] The last import and sorting was stuck at %1, but %2 - automatic reset, you can start again")
            .arg(m_phase == Phase::Scanning ? QStringLiteral("Phase 1 (Scanning)")
                 : m_phase == Phase::AwaitingUser ? QStringLiteral("Phase 2 (waiting for users)")
                                                  : QStringLiteral("Phase Three (Execution)"))
            .arg(why),
        Level::Warning);

    m_cancel.store(true);
    joinThreads();          // If the thread has just exited, join will return immediately
    m_cancel.store(false);
    m_phase = Phase::Idle;
    m_data.reset();
    m_windowSessionSerial = 0;
    return true;
}

} // namespace importdedupe
