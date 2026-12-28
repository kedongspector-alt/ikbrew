// SPDX-License-Identifier: GPL-3.0-or-later
// A normal dynamic executable: the thing we ask dyld to start.
#include <unistd.h>

int main(void) {
    write(1, "hello through dyld\n", 19);
    return 0;
}
