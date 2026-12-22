#include "banner/banner.h"

namespace banner {

std::string Frame(const std::string& line) {
    const std::string edge(line.size() + 4, BANNER_CHAR);
    return edge + "\n" + BANNER_CHAR + " " + line + " " + BANNER_CHAR + "\n" + edge;
}

}  // namespace banner
