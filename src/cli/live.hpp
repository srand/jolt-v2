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
#pragma once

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
    // unknown (80 then).
    Live(gopp::io::Writer& out, bool terminal, std::function<std::size_t()> width);
    ~Live();
    Live(const Live&) = delete;
    Live& operator=(const Live&) = delete;

    // Prints text above the region.
    void Print(std::string_view text);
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
    gopp::sync::Mutex mu_;
    std::vector<std::string> lines_;  // the region's, as given
    std::vector<std::string> shown_;  // the region's, as drawn
    bool hidden_ = false;             // the cursor is hidden
    bool closed_ = false;
};

}  // namespace jolt::cli
