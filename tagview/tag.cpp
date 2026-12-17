#include "tag.h"
#include "log.h"

#include <QRegularExpression>

#include <algorithm>

namespace {
TagLookup g_tagLookup;
}

void setTagLookup(TagLookup lookup)
{
    g_tagLookup=std::move(lookup);
}


int teTagList::initialize_push_back(const QString& str, bool forceSentence)
{
    return initialize_push_back(std::make_shared<teTag>(str, forceSentence));
}

int teTagList::initialize_push_back(const std::string &in, bool forceSentence)
{
    return initialize_push_back(QString::fromStdString(in), forceSentence);
}

int teTagList::initialize_push_back(std::shared_ptr<teTag> tag)
{
    if (remove_duplicate(tag, false)) {
        return -1;
    } else {
        tags.append(tag);
        connectTag(tag);
        // Building a list (a caption being loaded) is not an edit: it must not
        // land on the undo stack, and the state the first real edit starts from
        // has to include it.
        syncUndoBaseline();
        return tags.size() - 1;
    }
}

bool teTagList::remove_duplicate(std::shared_ptr<teTag> tag, bool keepself)
{
    std::lock_guard<std::recursive_mutex> lg(tagsMt);

    if (tag == nullptr && keepself == true)
        telog("[teTagList::remove_duplicate]:tag==nullptr&&keepself==true");

    bool ret = false;
    if (tag != nullptr) {
        for (int i = 0; i < tags.size(); ) {
            if (*tags[i] == *tag && tags[i] != tag) {
                if (keepself) {
                    erase(i);           // erase() already shrinks the list
                    ret = true;
                    continue;
                }
                return true;
            }
            ++i;
        }
        return ret;
    }

    for (int i = 0; i < tags.size(); ++i) {
        for (int j = i + 1; j < tags.size(); ) {
            if (*tags[i] == *tags[j]) {
                erase(j);
                ret = true;
                continue;
            }
            ++j;
        }
    }
    return ret;
}

std::shared_ptr<teTag> teTagList::takeErased(int id)
{
    std::lock_guard<std::recursive_mutex> lg(tagsMt);
    if (id < 0 || id >= tags.size()) {
        telog(QString("[teTagList::erase] index %1 out of range (size %2)").arg(id).arg(tags.size()));
        return nullptr;
    }
    std::shared_ptr<teTag> core = tags.takeAt(id);
    // The undo step is recorded now, but nothing is announced: the announcement
    // (notifyErased) runs the editors, and an editor may merge - which erases
    // further tags. That must not happen while a model sits between
    // beginRemoveRows() and endRemoveRows(): a nested structural change there
    // corrupts Qt's persistent indexes (the "persistent model indexes corrupted"
    // assert). The model calls notifyErased() once it is consistent again.
    onTagErased(core, id, false);
    return core;
}

void teTagList::notifyErased(std::shared_ptr<teTag> core,int id,bool ifemit)
{
    Q_UNUSED(id);
    if(!core)
        return;
    if(ifemit){
        emit tagErased(core);
        teemit(teCallbackType::edit);
    }
    core->teDisconnect(this);
    core->teemit(teCallbackType::destroy);
}

void teTagList::erase(int id)
{
    std::shared_ptr<teTag> core = takeErased(id);
    if(core)
        notifyErased(core,id,isTagsLoaded);
}

int teTagList::edit(std::shared_ptr<teTag> core, QString text, int removeDuplicate, bool ifemit)
{
    if (!core)
        return -1;

    {
        // Whether this is a change the user made - asked before the suppressor
        // below turns recording off for the duration of the call. A normalisation
        // pass (a list being read) rewrites words too, and that must not count as
        // the user touching the tag.
        const bool userGesture = recordingChanges();
        // read() announces the change itself (edit_with_layout), which is what
        // makes the tag widgets, the editors and the list view react at once
        // instead of waiting for the next repaint. The list records and re-emits
        // it below, so its own reaction is suppressed while it runs.
        ChangeSuppressor suppressor(this);
        std::lock_guard<std::recursive_mutex> lg(tagsMt);
        // Editing a tag - even entering the editor and confirming without changing
        // a word - is the user taking it back: the automatic merge that produced it
        // may happen again (see teTag::mergeSuppressed).
        if(userGesture)
            core->mergeSuppressed=false;
        core->read(text);
    }

    if ((removeDuplicate == 1 || removeDuplicate == 2) && !core->retired) {
        // Merging: the tag the user just renamed wins, every identical tag is
        // erased; returning early here would leave two identical tags in the list.
        //
        // A retired tag is skipped: an editor absorbed it while read() announced
        // the change (the clothes editor merges "brown boots" into "boots" and
        // retires the incoming tag) and the *survivor* now spells exactly what
        // this tag spells. "Keep this one, erase its twins" would then erase the
        // survivor - which is how adding "blue and white striped panties" next to
        // "panties" deleted both.
        remove_duplicate(core, true);
    }

    onTagEdited(core, ifemit);
    return core->retired ? -1 : 0;
}

int teTagList::edit(int index, QString text, int removeDuplicate, bool ifemit)
{
    std::shared_ptr<teTag> core;
    {
        std::lock_guard<std::recursive_mutex> lg(tagsMt);
        if (index < 0 || index >= tags.size()) {
            telog(QString("[teTagList::edit] index %1 out of range (size %2)").arg(index).arg(tags.size()));
            return -1;
        }
        core = tags.at(index);
    }
    return edit(core, text, removeDuplicate, ifemit);
}

int teTagList::insert(int pos, std::shared_ptr<teTag> tag, int removeDuplicate, bool ifSendSignal)
{
    if (!tag)
        return -1;
    if (removeDuplicate == 1 && remove_duplicate(tag, false))
        return -1;
    // Undo of an erase puts the tag back: it is alive again, so the retirement
    // marker has to go with it (a tag that sits in the list while marked would be
    // removed by the next purge, and its editors would let go of it).
    tag->retired = false;

    connectTag(tag);
    {
        std::lock_guard<std::recursive_mutex> lg(tagsMt);
        pos = std::clamp(pos, 0, int(tags.size()));
        tags.insert(pos, tag);
    }
    if (removeDuplicate == 2)
        remove_duplicate(tag, true);

    // Announce the insertion *after* the list is consistent: otherwise a slot
    // that inspects the list sees the tag missing, and rejected insertions are
    // announced too.
    onTagInserted(tag, pos, ifSendSignal);
    return 0;
}

void teTagList::move(int originPos, int newPos)
{
    std::shared_ptr<teTag> taketag;
    {
        std::lock_guard<std::recursive_mutex> lg(tagsMt);
        if (originPos < 0 || originPos >= tags.size()) {
            telog(QString("[teTagList::move] origin %1 out of range (size %2)").arg(originPos).arg(tags.size()));
            return;
        }
        taketag = tags.takeAt(originPos);
        newPos = std::clamp(newPos, 0, int(tags.size()));
        tags.insert(newPos, taketag);
    }
    onTagMoved(taketag, originPos, newPos);
}

void teTagList::move(std::shared_ptr<teTag> tag, int newPos)
{
    const int o = tags.indexOf(tag);
    if (o < 0) {
        telog("[teTagList::move]:could not find input tag in taglist");
        return;
    }
    move(o, newPos);
}

void teTagList::reorderBlock(int from, int count, int insertAt)
{
    if (count <= 0)
        return;

    QVector<std::shared_ptr<teTag>> block;
    {
        std::lock_guard<std::recursive_mutex> lg(tagsMt);
        if (from < 0 || from + count > int(tags.size())) {
            telog(QString("[teTagList::reorderBlock] block %1+%2 out of range (size %3)")
                      .arg(from).arg(count).arg(tags.size()));
            return;
        }
        block.reserve(count);
        for (int i = 0; i < count; ++i)
            block.append(tags.takeAt(from));
        insertAt = std::clamp(insertAt, 0, int(tags.size()));
        for (int i = 0; i < count; ++i)
            tags.insert(insertAt + i, block[i]);
    }

    isSaved = false;
    // One step for the whole block move, not one per row: a multi-row drag is a
    // single gesture, and undoing half of it makes no sense.
    ChangeRecorder recorder(this);
    emit tagMoved(block.first());
}

QString teTagList::toText()
{
    return serializePieces(size(), [this](int i) -> std::shared_ptr<teTag> {
        return tags[i];
    }, true);
}

bool teTagList::takeUndoSnapshot(teTagSnapshotList& out)
{
    // A gesture that is still open belongs to this undo: a click followed by
    // Ctrl+Z before the event loop came back is one step, not zero.
    commitChange();
    const teUndoHistory::Step* step = history.stepToUndo();
    if (!step)
        return false;
    out = step->before;
    history.stepUndone();
    return true;
}

bool teTagList::takeRedoSnapshot(teTagSnapshotList& out)
{
    commitChange();
    const teUndoHistory::Step* step = history.stepToRedo();
    if (!step)
        return false;
    out = step->after;
    history.stepRedone();
    return true;
}

teTag::teTag(const QList<teWord *> in){
    for(teWord*w:in)
        words.push_back(new teWord(w->text));
}

teTag::teTag(const QString &str, bool forceSentence){
    // Keep the flag: a tag built as a sentence must be edited in the sentence
    // window, not as a plain tag.
    read(str,true,forceSentence);
}

teTag::teTag(const char *str, bool forceSentence){
    read(QString(str),true,forceSentence);
}

teTag::teTag(teTag &&in):words(std::move(in.words)){
    info=in.info;
    marks=std::move(in.marks);
    markOrder=std::move(in.markOrder);
    decoration=std::move(in.decoration);
    decorationSet=in.decorationSet;
    tailChips=std::move(in.tailChips);
    mergeOrigin=std::move(in.mergeOrigin);
    mergeState=in.mergeState;
    mergeActive=in.mergeActive;
    mergeRecord=std::move(in.mergeRecord);
}

teTag &teTag::operator=(const teTag &in){
    if(!words.empty()){
        for(teWord*wc:words)
            delete wc;
        words.clear();
    }
    for(teWord*wc:in.words)
        words.push_back(new teWord{*wc});
    weight=in.weight;
    marks=in.marks;
    markOrder=in.markOrder;
    decoration=in.decoration;
    decorationSet=in.decorationSet;
    tailChips=in.tailChips;
    mergeOrigin=in.mergeOrigin;
    mergeState=in.mergeState;
    mergeActive=in.mergeActive;
    mergeRecord=in.mergeRecord;
    edited();
    return *this;
}

void teTag::read(const QString &str, bool ifclear, bool forceSentence)
{
    if (ifclear)
        clear();

    QString text = str.trimmed();

    // Force sentence mode: used for the result of openpath / splitTextToPieces
    if (forceSentence) {
        if (!text.endsWith('.'))
            text += '.';

        words.push_back(new teWord(text));
        type = sentence;

        if (ifclear)
            edited_with_layout();
        return;
    }

    // A tag the program's table knows is a tag, whatever dots it contains
    // (". .", "...", "ssss.gridman").
    const bool knownTag = g_tagLookup && g_tagLookup(text);

    // Manually adding a tag: if it ends with a period right after a word
    // character, treat it as a sentence. ". ." and friends end in '.' too,
    // but their last dot is isolated (space before it) - a danbooru symbol
    // tag, not a sentence.
    if (!knownTag && text.endsWith('.') && text.size() >= 2 && text[text.size() - 2] != ' ') {
        words.push_back(new teWord(text));
        type = sentence;

        if (ifclear)
            edited_with_layout();
        return;
    }

    // Logic for normal tags
    QStringList result;
    QStringList wordlist;

    if (text.indexOf("(") != -1 || text.indexOf(")") != -1) {
        QRegularExpression regex(R"(\\\(|\(|\\\)|\))");
        int lastIndex = 0;
        QRegularExpressionMatchIterator it = regex.globalMatch(text);
        while (it.hasNext()) {
            QRegularExpressionMatch match = it.next();
            int start = match.capturedStart();
            if (start > lastIndex)
                result.append(text.mid(lastIndex, start - lastIndex));
            result.append(match.captured());
            lastIndex = match.capturedEnd();
        }
        if (lastIndex < text.length())
            result.append(text.mid(lastIndex));
    } else {
        result = {text};
    }

    for (QString s : result)
        wordlist.append(s.split(" ", Qt::SkipEmptyParts));

    for (QString &tmpword : wordlist)
        words.push_back(new teWord(std::move(tmpword)));

    type = tag;

    if (ifclear)
        edited_with_layout();   // read() rebuilds the words; the list listens to this one
}

teWord *teTag::takeWordAt(int index, bool ifSendSignal){
    while(index<0)index += words.size();
    teWord* wc = words.takeAt(index);
    // The word widget (if the list that shows this tag owns one) is rebuilt from
    // the core by the edited_with_layout() below, so nothing has to be unplugged
    // here any more: the tag does not know about widgets at all.
    if(ifSendSignal)
        edited_with_layout();
    return wc;
}

bool teTag::operator==(const teTag &in) const{
    if(this->words.size()!=in.words.size()) return false;
    else{
        int size = words.size();
        for(int i =0;i<size;++i){
            if(words[i]->text!=in.words[i]->text)
                return false;
        }
        return true;
    }
}

teTag::operator QString() const
{
    QString out;

    auto isOpenParen = [](const QString& s) {
        return s == "(" || s == R"(\()";
    };

    auto isCloseParen = [](const QString& s) {
        return s == ")" || s == R"(\))";
    };

    QString prev;
    bool first = true;

    for (teWord* word : words) {
        if (!word)
            continue;

        const QString cur = word->text;

        if (first) {
            out += cur;
            prev = cur;
            first = false;
            continue;
        }

        // The only two situations without spaces:
        // 1. After the left bracket
        // 2. Before the right bracket
        if (!isOpenParen(prev) && !isCloseParen(cur))
            out += ' ';

        out += cur;
        prev = cur;
    }

    return out;
}

teTag::~teTag(){
    onDestroy();
    clear();
}

teWord::~teWord(){
    // Nothing to release: the tag widget owns its word widgets (they are its
    // layout's children), so a word is data plus signals.
}

namespace {
bool g_normalizeTagText=false;
}

void setTagTextNormalization(bool on)
{
    g_normalizeTagText=on;
}

bool tagTextNormalization()
{
    return g_normalizeTagText;
}

QString normalizeTagText(const QString& text)
{
    if(text.isEmpty())
        return text;
    QString out=text;
    out.replace(QLatin1Char('_'),QLatin1Char(' '));
    out.replace(QStringLiteral("\\("),QStringLiteral("("));
    out.replace(QStringLiteral("\\)"),QStringLiteral(")"));
    return out;
}

QList<ParsedPiece> splitTextToPieces(const QString& raw)
{
    QList<ParsedPiece> out;
    auto pieceText=[](QString text){
        return g_normalizeTagText?normalizeTagText(text):text;
    };

    QString text = raw;
    text.replace("\r\n", "\n");
    text.replace('\r', '\n');

    const QStringList lines =
        text.split('\n', Qt::KeepEmptyParts);

    // Determine whether the "..." at the current position belongs to three consecutive points.
    // As long as this is "...", any of the '.'s must not be regarded as a period.
    auto isEllipsis = [](const QString& line, int pos) -> bool {
        return pos >= 0 &&
               pos + 3 <= line.size() &&
               line.mid(pos, 3) == "...";
    };

    // Find the real full stop.
    //
    // For example:
    //   "abc." -> found
    //   "d..." -> not found
    //   "..." -> not found
    //   "abc...,def" -> not found
    //   ". ." -> not found (danbooru symbol tag, there are spaces before and after the dot)
    // The comma-separated piece a dot sits in, trimmed. If that piece is a tag
    // the program knows, the dot is part of the tag and must not end a sentence.
    auto pieceAround = [](const QString& line, int pos) -> QString {
        int from = line.lastIndexOf(',', pos) + 1;
        int to = line.indexOf(',', pos);
        if (to < 0)
            to = line.size();
        return line.mid(from, to - from).trimmed();
    };

    // The word around a dot (a space-delimited run, punctuation at its ends
    // dropped) and whether the dot sits *inside* it. A tag may also appear in a
    // sentence ("she is looking at ssss.gridman."): there the last dot is the
    // sentence end while the dot inside the tag is not.
    auto wordAround = [](const QString& line, int pos) -> QPair<QString,bool> {
        int from = pos, to = pos;
        while (from > 0 && !line[from - 1].isSpace())
            --from;
        while (to < line.size() && !line[to].isSpace())
            ++to;
        QString run = line.mid(from, to - from);
        auto isPunct = [](QChar c) {
            return c == '.' || c == ',' || c == '(' || c == ')' || c == '\\';
        };
        auto inside = false;
        for (int i = pos - from + 1; i < run.size(); ++i)
            if (!isPunct(run[i])) {
                inside = true;
                break;
            }
        int a = 0, b = run.size();
        while (a < b && isPunct(run[a]))
            ++a;
        while (b > a && isPunct(run[b - 1]))
            --b;
        return {run.mid(a, b - a), inside};
    };

    auto findSentenceDot =
        [&](const QString& line, int start) -> int
    {
        int pos = start;

        while (pos < line.size()) {
            if (line[pos] != '.') {
                ++pos;
                continue;
            }

            // "ssss.gridman", ". .", "...": the piece is a tag of the table, so
            // none of its dots is a sentence end.
            if (g_tagLookup && g_tagLookup(pieceAround(line, pos))) {
                ++pos;
                continue;
            }
            // A known tag in the middle of a sentence keeps its inner dot.
            if (g_tagLookup) {
                const QPair<QString,bool> word = wordAround(line, pos);
                if (word.second && g_tagLookup(word.first)) {
                    ++pos;
                    continue;
                }
            }

            // "...": jump over the entire group of three points
            if (isEllipsis(line, pos)) {
                pos += 3;
                continue;
            }

            // '.' must be preceded by a word character (not a space) to be a period: ". ." This type of symbol tag
            // The point is isolated, preceded by a space or the beginning of a line, and must not be used as the end of a sentence.
            if (pos == 0 || line[pos - 1] == ' ') {
                ++pos;
                continue;
            }

            // A single '.' is the real period
            return pos;
        }

        return -1;
    };

    for (QString line : lines) {
        line = line.trimmed();

        if (line.isEmpty())
            continue;

        /*
         * First determine whether there is a real period in this line.
         *
         * No real period:
         * Processed exactly as normal tag.
         *
         * For example:
         *     ...,a,b,d...,...
         *
         * Get:
         *     ...
         *     a
         *     b
         *     d...
         *     ...
         */
        const int firstDot =
            findSentenceDot(line, 0);

        if (firstDot < 0) {
            const QStringList parts =
                line.split(',', Qt::SkipEmptyParts);

            for (QString part : parts) {
                part = part.trimmed();

                if (!part.isEmpty())
                    out.push_back({pieceText(part), false});
            }

            continue;
        }

        /*
         * There is a real period in this line,
         * Therefore it is parsed according to sentence.
         *
         * Note:
         * All commas inside sentence are retained.
         * Can no longer be split using ','.
         */
        int start = 0;

        while (start < line.size()) {
            const int dot =
                findSentenceDot(line, start);

            if (dot < 0) {
                QString tail =
                    line.mid(start).trimmed();

                if (!tail.isEmpty()) {
                    const QStringList parts =
                        tail.split(',', Qt::SkipEmptyParts);

                    for (QString part : parts) {
                        part = part.trimmed();

                        if (!part.isEmpty())
                            out.push_back({pieceText(part), false});
                    }
                }

                break;
            }

            QString piece =
                line.mid(start, dot - start + 1).trimmed();

            if (!piece.isEmpty())
                out.push_back({pieceText(piece), true});

            start = dot + 1;

            while (start < line.size() &&
                   line[start].isSpace()) {
                ++start;
            }
        }
    }

    return out;
}
