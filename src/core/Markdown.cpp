// SPDX-License-Identifier: GPL-2.0-only
#include "core/Markdown.h"

#include "core/Math.h"

#include <QHash>
#include <QRegularExpression>

namespace talos::markdown {

using namespace Qt::StringLiterals;

namespace {

struct Fence {
    QChar ch;
    int length = 0;
    QString info;
};

/// An opening or closing code fence: up to three spaces of indent, then at
/// least three backticks or tildes.
bool parseFence(QStringView line, Fence *out)
{
    int i = 0;
    while (i < line.size() && i < 3 && line.at(i) == u' ')
        ++i;
    if (i >= line.size())
        return false;
    const QChar ch = line.at(i);
    if (ch != u'`' && ch != u'~')
        return false;
    int n = 0;
    while (i + n < line.size() && line.at(i + n) == ch)
        ++n;
    if (n < 3)
        return false;
    const QString info = line.sliced(i + n).trimmed().toString();
    // A backtick fence's info string cannot itself contain backticks; that
    // is inline code which happens to start a line.
    if (ch == u'`' && info.contains(u'`'))
        return false;
    out->ch = ch;
    out->length = n;
    out->info = info;
    return true;
}

/// Text that must come out of the Markdown renderer as written.
QString escapeMarkup(const QString &text)
{
    QString out;
    out.reserve(text.size() + 8);
    for (const QChar c : text) {
        if (u"\\`*_[]<"_s.contains(c))
            out += u'\\';
        out += c;
    }
    return out;
}

/// Where the run of @p run underscores at @p at, which opens emphasis,
/// closes it, or -1. Qt reads underscores as underline, not emphasis.
qsizetype underscoreClose(const QString &text, qsizetype at, int run)
{
    const qsizetype n = text.size();
    if (run > 3 || at + run >= n || text.at(at + run).isSpace() || text.at(at + run) == u'_')
        return -1;
    if (at > 0 && text.at(at - 1).isLetterOrNumber())
        return -1;
    // Inside a link's address the underscores are part of it.
    const qsizetype word = qMax(text.lastIndexOf(u' ', at), text.lastIndexOf(u'\n', at)) + 1;
    const QStringView before = QStringView(text).sliced(word, at - word);
    if (before.contains(u"://"_s) || before.contains(u"]("_s))
        return -1;
    for (qsizetype j = at + run; j < n && j - at <= 1000;) {
        const QChar d = text.at(j);
        if (d == u'`')
            return -1;
        if (d == u'\\') {
            j += 2;
            continue;
        }
        if (d != u'_') {
            ++j;
            continue;
        }
        int r = 1;
        while (j + r < n && text.at(j + r) == u'_')
            ++r;
        if (r == run && !text.at(j - 1).isSpace()
            && (j + r >= n || !text.at(j + r).isLetterOrNumber()))
            return j;
        j += r;
    }
    return -1;
}

/// Make prose safe to hand to a rich-text item.
///
/// The text item would fetch every image the Markdown names, and render any
/// HTML in it. Neither should happen by merely displaying a reply, so an
/// image becomes an ordinary link the reader can choose to open, and an HTML
/// tag is shown as the characters it is. Inline code is left alone.
QString disarm(const QString &text)
{
    static const QRegularExpression image(
        u"\\G!\\[([^\\]\\n]*)\\]\\(\\s*<?([^)\\s>]+)>?[^)\\n]*\\)"_s);
    static const QRegularExpression autolink(
        u"\\G<(?:https?://|mailto:)[^\\s<>]*>"_s, QRegularExpression::CaseInsensitiveOption);
    QString out;
    out.reserve(text.size() + 16);
    qsizetype i = 0;
    const qsizetype n = text.size();
    QHash<qsizetype, int> emphasisEnds;
    while (i < n) {
        const QChar c = text.at(i);
        if (const int run = emphasisEnds.take(i)) {
            out += QString(run, u'*');
            i += run;
            continue;
        }
        if (c == u'`') {
            // A code span: a run of backticks up to the next run of the
            // same length. Without one, the backticks are just characters.
            qsizetype run = 1;
            while (i + run < n && text.at(i + run) == u'`')
                ++run;
            qsizetype close = -1;
            for (qsizetype j = i + run; j < n;) {
                if (text.at(j) != u'`') {
                    ++j;
                    continue;
                }
                qsizetype r = 1;
                while (j + r < n && text.at(j + r) == u'`')
                    ++r;
                if (r == run) {
                    close = j;
                    break;
                }
                j += r;
            }
            const qsizetype end = close < 0 ? i + run : close + run;
            out += QStringView(text).sliced(i, end - i);
            i = end;
            continue;
        }
        // Inline mathematics, \\( … \\) or $ … $, becomes readable text. A
        // dollar sign is only taken as mathematics when it closes on the
        // same line the way a formula does, so "$5 and $10" stays money.
        if (c == u'\\' && i + 1 < n && text.at(i + 1) == u'(') {
            const qsizetype close = text.indexOf(u"\\)"_s, i + 2);
            if (close > 0 && !QStringView(text).sliced(i, close - i).contains(u'\n')) {
                out += escapeMarkup(math::toUnicode(text.mid(i + 2, close - i - 2)));
                i = close + 2;
                continue;
            }
        }
        if (c == u'$' && i + 1 < n && !text.at(i + 1).isSpace() && text.at(i + 1) != u'$') {
            qsizetype close = -1;
            for (qsizetype j = i + 1; j < n && j - i <= 240; ++j) {
                const QChar d = text.at(j);
                if (d == u'\n' || d == u'`')
                    break;
                if (d == u'\\') {
                    ++j;
                    continue;
                }
                if (d == u'$') {
                    const bool tight = !text.at(j - 1).isSpace();
                    const bool ends = j + 1 >= n || !text.at(j + 1).isLetterOrNumber();
                    if (tight && ends)
                        close = j;
                    break;
                }
            }
            if (close > i + 1) {
                out += escapeMarkup(math::toUnicode(text.mid(i + 1, close - i - 1)));
                i = close + 1;
                continue;
            }
        }
        if (c == u'\\' && i + 1 < n) {
            // An escaped character stays escaped.
            out += c;
            out += text.at(i + 1);
            i += 2;
            continue;
        }
        if (c == u'_') {
            int run = 1;
            while (i + run < n && text.at(i + run) == u'_')
                ++run;
            const qsizetype close = underscoreClose(text, i, run);
            out += QString(run, close < 0 ? u'_' : u'*');
            if (close >= 0)
                emphasisEnds.insert(close, run);
            i += run;
            continue;
        }
        if (c == u'!') {
            const auto m = image.match(text, i);
            if (m.hasMatch()) {
                const QString alt = m.captured(1).trimmed();
                out += u'[' + (alt.isEmpty() ? u"image"_s : alt) + u"]("_s + m.captured(2) + u')';
                i = m.capturedEnd();
                continue;
            }
        }
        if (c == u'<' && i + 1 < n) {
            const QChar next = text.at(i + 1);
            const auto link = autolink.match(text, i);
            if (link.hasMatch()) {
                out += link.capturedView();
                i = link.capturedEnd();
                continue;
            }
            if (next.isLetter() || next == u'/' || next == u'!' || next == u'?') {
                out += u"&lt;"_s;
                ++i;
                continue;
            }
        }
        out += c;
        ++i;
    }
    return out;
}

/// A line that begins a list item: "- x", "* x", "+ x", "1. x" or "1) x",
/// under up to three spaces of indent.
bool startsListItem(QStringView line)
{
    int i = 0;
    while (i < line.size() && i < 3 && line.at(i) == u' ')
        ++i;
    if (i >= line.size())
        return false;
    const QChar c = line.at(i);
    if (c == u'-' || c == u'*' || c == u'+')
        return i + 1 < line.size() && line.at(i + 1) == u' ';
    int digits = 0;
    while (i + digits < line.size() && digits < 9 && line.at(i + digits).isDigit())
        ++digits;
    if (digits == 0 || i + digits + 1 >= line.size())
        return false;
    const QChar after = line.at(i + digits);
    return (after == u'.' || after == u')') && line.at(i + digits + 1) == u' ';
}

bool startsQuote(QStringView line)
{
    return line.trimmed().startsWith(u'>');
}

/// Prose cut where one block of the page ends and the next begins: a blank
/// line, then something that is not more of the same list or quotation.
///
/// Each piece is laid out as a text of its own. A reply that is streaming
/// in only ever changes its last piece, so the work per frame is that
/// paragraph, not everything written so far; and the pieces stand a little
/// apart, as paragraphs should.
QList<QStringList> paragraphs(const QStringList &lines)
{
    // "[1]: https://…" defines a link for the whole text, wherever the
    // reference is: such a text has to stay in one piece.
    static const QRegularExpression definition(u"^ {0,3}\\[[^\\]]+\\]:\\s*\\S"_s);
    for (const QString &line : lines) {
        if (definition.match(line).hasMatch())
            return {lines};
    }
    enum Kind { Plain, List, Quote };
    QList<QStringList> out;
    QStringList piece;
    Kind kind = Plain;
    int blanks = 0;
    for (const QString &line : lines) {
        if (line.trimmed().isEmpty()) {
            ++blanks;
            continue;
        }
        const bool indented = line.startsWith(u"  "_s) || line.startsWith(u'\t');
        if (blanks > 0 && !piece.isEmpty()) {
            // After a gap a list goes on with another item or with text
            // set under one; a quotation goes on with another quoted line.
            const bool goesOn = (kind == List && (indented || startsListItem(line)))
                || (kind == Quote && startsQuote(line));
            if (goesOn) {
                for (int i = 0; i < blanks; ++i)
                    piece << QString();
            } else {
                out << piece;
                piece.clear();
                kind = Plain;
            }
        }
        blanks = 0;
        // A list or quotation may begin straight under a line of text.
        if (startsListItem(line))
            kind = List;
        else if (kind == Plain && startsQuote(line))
            kind = Quote;
        piece << line;
    }
    if (!piece.isEmpty())
        out << piece;
    return out;
}

/// A line break in a message is meant, as in any chat: Markdown would run
/// the lines of a paragraph together. Tables and underlined headings keep
/// their lines as they are.
QStringList keepLineBreaks(QStringList lines)
{
    static const QRegularExpression tableRule(
        u"^\\s*\\|?\\s*:?-+:?\\s*(\\|\\s*:?-+:?\\s*)+\\|?\\s*$"_s);
    static const QRegularExpression underline(u"^ {0,3}(=+|-+)\\s*$"_s);
    static const QRegularExpression block(u"^ {0,3}(#{1,6}(\\s|$)|>|\\[[^\\]]+\\]:)"_s);
    for (const QString &line : lines) {
        if (tableRule.match(line).hasMatch())
            return lines;
    }
    for (qsizetype i = 0; i + 1 < lines.size(); ++i) {
        const QString &line = lines.at(i);
        const QString &next = lines.at(i + 1);
        if (line.trimmed().isEmpty() || next.trimmed().isEmpty() || line.endsWith(u"  "_s)
            || line.endsWith(u'\\') || block.match(line).hasMatch()
            || underline.match(next).hasMatch() || block.match(next).hasMatch()
            || startsListItem(next))
            continue;
        lines[i] += u"  "_s;
    }
    return lines;
}

void pushText(QVariantList &blocks, QStringList &lines)
{
    const QList<QStringList> pieces = paragraphs(lines);
    lines.clear();
    for (const QStringList &piece : pieces) {
        const QString text = disarm(keepLineBreaks(piece).join(u'\n').trimmed());
        if (!text.isEmpty())
            blocks.append(QVariantMap{{u"type"_s, u"text"_s}, {u"text"_s, text}});
    }
}

} // namespace

QVariantList split(const QString &text)
{
    QVariantList blocks;
    QStringList prose;
    QStringList code;
    bool inCode = false;
    Fence open;
    bool inMath = false;
    QString mathClose;
    QStringList math;

    const auto lines = QStringView(text).split(u'\n');
    for (QStringView raw : lines) {
        QStringView line = raw;
        if (line.endsWith(u'\r'))
            line.chop(1);
        // Display mathematics: $$ … $$ or \\[ … \\], on one line or several.
        if (!inCode) {
            const QStringView t = line.trimmed();
            const auto pushMath = [&](const QString &tex) {
                pushText(blocks, prose);
                const QString shown = math::toUnicode(tex);
                if (!shown.isEmpty()) {
                    blocks.append(QVariantMap{{u"type"_s, u"math"_s}, {u"text"_s, shown},
                                              {u"tex"_s, tex.trimmed()}});
                }
            };
            if (inMath) {
                const bool closes = t.endsWith(mathClose);
                math << (closes ? t.chopped(mathClose.size()) : line).toString();
                if (closes) {
                    pushMath(math.join(u'\n'));
                    math.clear();
                    inMath = false;
                }
                continue;
            }
            bool handled = false;
            for (const auto &[opener, closer] : {std::pair{u"$$"_s, u"$$"_s},
                                              std::pair{u"\\["_s, u"\\]"_s}}) {
                if (!t.startsWith(opener))
                    continue;
                const QStringView rest = t.sliced(opener.size());
                if (!rest.isEmpty() && rest.endsWith(closer)) {
                    pushMath(rest.chopped(closer.size()).toString());
                } else {
                    inMath = true;
                    mathClose = closer;
                    math << rest.toString();
                }
                handled = true;
                break;
            }
            if (handled)
                continue;
        }
        Fence f;
        const bool isFence = parseFence(line, &f);
        if (!inCode) {
            if (isFence) {
                pushText(blocks, prose);
                inCode = true;
                open = f;
                code.clear();
            } else {
                prose << line.toString();
            }
            continue;
        }
        if (isFence && f.ch == open.ch && f.length >= open.length && f.info.isEmpty()) {
            blocks.append(QVariantMap{
                {u"type"_s, u"code"_s},
                {u"lang"_s, open.info.section(u' ', 0, 0).toLower()},
                {u"code"_s, code.join(u'\n')},
                {u"closed"_s, true},
            });
            inCode = false;
            continue;
        }
        code << line.toString();
    }
    if (inMath) {
        // Still arriving: show what there is.
        pushText(blocks, prose);
        const QString shown = math::toUnicode(math.join(u'\n'));
        if (!shown.isEmpty())
            blocks.append(QVariantMap{{u"type"_s, u"math"_s}, {u"text"_s, shown}});
    } else if (inCode) {
        blocks.append(QVariantMap{
            {u"type"_s, u"code"_s},
            {u"lang"_s, open.info.section(u' ', 0, 0).toLower()},
            {u"code"_s, code.join(u'\n')},
            {u"closed"_s, false},
        });
    } else {
        pushText(blocks, prose);
    }
    return blocks;
}

QString toSpeech(const QString &text)
{
    QString out;
    const QVariantList blocks = split(text);
    for (const QVariant &b : blocks) {
        const QVariantMap m = b.toMap();
        if (m.value(u"type"_s).toString() == "code"_L1) {
            out += u" Code block omitted. "_s;
            continue;
        }
        out += m.value(u"text"_s).toString() + u'\n';
    }
    // split() showed HTML tags as text; say them as they were written.
    out.replace(u"&lt;"_s, u"<"_s);
    static const QRegularExpression image(u"!\\[([^\\]]*)\\]\\([^)]*\\)"_s);
    out.replace(image, u"\\1"_s);
    static const QRegularExpression link(u"\\[([^\\]]+)\\]\\([^)]*\\)"_s);
    out.replace(link, u"\\1"_s);
    static const QRegularExpression heading(u"^\\s{0,3}#{1,6}\\s+"_s,
                                            QRegularExpression::MultilineOption);
    out.remove(heading);
    static const QRegularExpression bullet(u"^\\s*([-*+]|\\d+[.)])\\s+"_s,
                                           QRegularExpression::MultilineOption);
    out.remove(bullet);
    static const QRegularExpression quote(u"^\\s*>+\\s?"_s, QRegularExpression::MultilineOption);
    out.remove(quote);
    static const QRegularExpression tableRule(u"^\\s*\\|?[\\s:|-]+\\|[\\s:|-]*$"_s,
                                              QRegularExpression::MultilineOption);
    out.remove(tableRule);
    static const QRegularExpression marks(u"[*_~`|]+"_s);
    out.replace(marks, u" "_s);
    static const QRegularExpression url(u"https?://\\S+"_s);
    out.replace(url, u"link"_s);
    static const QRegularExpression spaces(u"[ \\t]+"_s);
    out.replace(spaces, u" "_s);
    return out.trimmed();
}

} // namespace talos::markdown
