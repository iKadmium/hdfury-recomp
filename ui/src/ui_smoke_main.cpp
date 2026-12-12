// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>

#include "hdfury/ui/smoke.h"

int main()
{
    std::printf("%s\n", hdfury::ui::smoke().c_str());
    return 0;
}
