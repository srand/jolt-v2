#include <unistd.h>

#include <iostream>

// Prints whether the root file system it runs in has busybox.
int main() {
    bool busybox = access("/bin/busybox", X_OK) == 0;
    std::cout << "hello from " << (busybox ? "an image with /bin/busybox" : "a root without /bin/busybox") << "\n";
    return 0;
}
