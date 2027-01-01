// A question that stands between the user and a page, and the box that it is asked in. The browser asks; what the page says there is the page's, and stands apart.
#pragma once

#include "Chooser.h"
#include "Ink.h"
#include "LineEdit.h"
#include <optional>
#include <wtf/CompletionHandler.h>
#include <wtf/MonotonicTime.h>

namespace Boosty {

struct Answer {
    bool isYes { false };
    bool isLast { false }; // and no more of these questions
    Vector<String> fields;
    bool isGiven { false }; // by the user; else nobody was there to give one
};

struct Question {
    struct Field {
        String name;
        String text;
        bool isSecret { false };
        // What stands there is where the answer begins: it is written on from there, and not anew.
        bool isBeginning { false };
    };

    String who; // the browser's words: whose question it is
    String words; // the page's, as it sent them
    String warning; // the browser's
    Vector<Field> fields;
    String yes;
    String no; // null where there is nothing to refuse
    bool maySilence { false };
    CompletionHandler<void(Answer&&)> answer;
    // For a question whose first field names a file: what lies there is shown below it.
    WeakPtr<Chooser> files { };
    bool isOfPage { false }; // the page asks, and can be told that it asks too much
    bool outlivesPage { false }; // it is about something that does not go with the page
    uint64_t downloadNumber { 0 }; // stable while the question changes tabs
    bool isEarlierFile() const { return outlivesPage && !isOfPage; }
    void pageEnded(bool maySilenceFiles) { isOfPage = false; maySilence = maySilenceFiles; }
};

class Sheet {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Sheet);
public:
    explicit Sheet(Question&&);
    // Hands the answer on, or a refusal when the user gave none. What comes of it may reach the tab again: it has let go of the box by then.
    ~Sheet();

    enum class Did : uint8_t { Nothing, Changed, Answered };
    Did handleKey(const Event&);
    // A button that goes down at a point of the box.
    Did handleClick(const IntPoint& point, const IntRect& place, bool extends, MonotonicTime when);

    uint64_t number() const { return m_number; }
    size_t field() const { return m_field; }
    // The field that is written, null for none, and whether it is shown as dots.
    const LineEdit* edit() const { return m_edits.isEmpty() ? nullptr : &m_edits[m_field]; }
    bool isSecret() const { return !m_edits.isEmpty() && m_question.fields[m_field].isSecret; }

    // The box begins at (0, 0). Where the room is too low for all of it, the page's words are cut first and the offers then.
    int heightFor(int width, int room) const;
    void paint(Ink&, const IntRect&, const Colors&, bool isActive);
    // The user has it before their eyes there from now on, or once more.
    void awaitPaint() { m_shownAt = std::nullopt; }
    void wasShown(const IntRect&);
    void isShownAnew(MonotonicTime when = MonotonicTime::now());
    // What the user does now is meant for it.
    bool takesAnswers(MonotonicTime when = MonotonicTime::now()) const;
    bool takesClicks(MonotonicTime when = MonotonicTime::now()) const;
    const Question& question() const { return m_question; }
    bool silencesPage() const { return m_question.isOfPage && m_answer && m_answer->isLast; }
    bool silencesEarlierFiles() const { return m_question.isEarlierFile() && m_answer && m_answer->isLast; }
    void pageEnded(bool maySilenceFiles)
    {
        if (m_question.maySilence != maySilenceFiles)
            awaitPaint();
        m_question.pageEnded(maySilenceFiles);
        m_layout = std::nullopt;
    }
    Question takeFileQuestion();

    // For a test, empty before the user has seen it: "WHO|THE PAGE'S LINES, a slash between two|THE WARNING|FIELDS, a comma between two, a secret one as its length|the field that is written in,
    // from 1|the buttons", and for one about a file "|what lies there, a comma between two, > before the one that is chosen".
    // A clipped name or warning ends in " (cut)", a clipped button in " (out of sight)".
    String state() const;

private:
    enum class Part : uint8_t { Yes, No, Silence };
    struct Chip {
        Part part;
        String key;
        String label;
        IntRect rect;
    };
    struct Layout {
        int width { 0 };
        int room { 0 };
        String who;
        Vector<String> names;
        Vector<String> warnings;
        bool nameCut { false };
        bool warningCut { false };
        Vector<String> lines;
        int linesTop { 0 };
        int warningTop { 0 };
        Vector<IntRect> fields;
        Vector<IntRect> offers;
        Vector<Chip> chips;
        int height { 0 };
    };

    const Layout& layoutFor(int width, int room) const;
    Layout makeLayout(int width, int room) const;
    size_t offersInSight(const Layout&) const;
    void lookAfterOffers();
    Did answer(Part);
    void takeOffer(size_t);
    String shownText(size_t field) const;
    int scrolled(size_t field, int width) const;

    // Boxes are made on the main thread. A later one may have the same address.
    inline static uint64_t s_lastNumber { 0 };
    const uint64_t m_number { ++s_lastNumber };
    Question m_question;
    Vector<LineEdit> m_edits;
    size_t m_field { 0 };
    size_t m_offer { notFound };
    unsigned m_offersVersion { 0 }; // as they were painted
    std::optional<Answer> m_answer;
    std::optional<MonotonicTime> m_shownAt;
    MonotonicTime m_movedAt;
    IntRect m_place;
    mutable std::optional<Layout> m_layout;
    int m_width { 0 }; // as it was painted
    int m_height { 0 };
};

} // namespace Boosty
