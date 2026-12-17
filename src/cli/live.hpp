// jolt build's output on a terminal (ENGINE-006 rules 14, 15 and 26): lines
// printed above a live region at the bottom, the transfer lines and the
// status line, which is redrawn in place.
//
// Each change is one frame, written with one write: the region erased (the
// cursor moved up to its first row), the new lines, the region drawn again,
// wrapped in synchronized output (DEC mode 2026), which terminals that know
// it show at once and others ignore. Its lines are cut to one column less
// than the terminal's width, asked before each frame, so that none wraps and
// the region's height is its number of lines. The cursor is hidden while
// the region is shown. Without a terminal, printed text is written as it is,
// and nothing else.
//
// A job's output goes on the stream its command wrote it to (ENGINE-006
// rules 7 and 28): what it wrote to stderr on err, in red if asked, the
// region erased before it and drawn again after it, as stdout and stderr
// may be the same terminal.
#pragma once

#include "sandbox/sandbox.hpp"

#include <gopp/io.hpp>
#include <gopp/sync.hpp>

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace jolt::cli {

class Live {
public:
    // out is a terminal if terminal; width gives its width in columns, 0 if
    // unknown (80 then). err is the client's stderr; red: a job's stderr
    // is written in red on it (Red); grey: a job's stdout is written in
    // grey on out (Grey).
    Live(gopp::io::Writer& out, bool terminal, std::function<std::size_t()> width, gopp::io::Writer& err, bool red,
         bool grey = false);
    // A job's stderr on out too, not in red.
    Live(gopp::io::Writer& out, bool terminal, std::function<std::size_t()> width) : Live(out, terminal, std::move(width), out, false) {}
    ~Live();
    Live(const Live&) = delete;
    Live& operator=(const Live&) = delete;

    // Prints text above the region.
    void Print(std::string_view text);
    // Prints a job's line above the region, and then its output, each part
    // on its stream, as one: nothing else is written in between. A
    // newline ends the output if it doesn't end with one.
    void PrintJob(std::string_view line, const std::vector<sandbox::OutputPart>& output);
    // Replaces the region's lines; redrawn if what it shows changes.
    void Update(std::vector<std::string> lines);
    // Erases the region and shows the cursor again; later prints go as
    // they are, and updates are ignored.
    void Close();

private:
    // The frame that prints text and draws the region; empty if nothing
    // changes. Under mu_.
    std::string frame(std::string_view text);
    void write(const std::string& bytes);

    gopp::io::Writer& out_;
    const bool terminal_;
    std::function<std::size_t()> width_;
    gopp::io::Writer& err_;
    const bool red_;
    const bool grey_;
    gopp::sync::Mutex mu_;
    std::vector<std::string> lines_;  // the region's, as given
    std::vector<std::string> shown_;  // the region's, as drawn
    bool hidden_ = false;             // the cursor is hidden
    bool closed_ = false;
};

// text in red (ENGINE-006 rule 28): each of its lines starts with
// "\x1b[31m" and ends, before its newline, with "\x1b[0m"; the last too
// if it has no newline. Empty if text is.
std::string Red(std::string_view text);
// text in grey, "\x1b[90m" in place of Red's "\x1b[31m" (ENGINE-006 rule
// 28): a job's stdout.
std::string Grey(std::string_view text);

}  // namespace jolt::cli
