// Shell completion of build requests (CLI-001): what the Tab key offers for
// the word being typed where a command takes a request.
#pragma once

#include <string>
#include <utility>
#include <vector>

namespace jolt::cli {

// Where the word is: an argument of jolt build, jolt clean, jolt generate compdb
// (IDE-002) or jolt inspect, or the value of their -d, --default (CLI-001
// rule 2).
enum class CompleteFor { build, clean, compdb, inspect, default_option };

struct CompleteResult {
    // Each candidate replaces the whole word (rule 12); a description, if
    // any, follows a tab (rule 13).
    std::vector<std::string> candidates;
    bool no_space = false;    // the request can continue after it (rule 11)
    bool keep_order = false;  // allowed values, in the order declared (rule 7)
};

// The candidates for word, typed in directory cwd; defaults are the -d
// options given before it, as SessionOptions::defaults holds them. None
// when anything is wrong (rule 14); nothing is printed.
CompleteResult CompleteRequest(CompleteFor what, const std::string& word, const std::string& cwd,
                               const std::vector<std::pair<std::string, std::string>>& defaults);

// The script jolt completion bash prints: cobra's, which joins the words
// bash splits at ':' and '=' only, with '@' joined too, and each candidate
// cut where bash's word starts, after the last character of the typed word
// that COMP_WORDBREAKS holds, whichever it is (rule 12).
std::string FixBashScript(std::string script);

}  // namespace jolt::cli
