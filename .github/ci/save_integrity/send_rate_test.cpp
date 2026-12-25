#include "coop/net/send_rate_control.h"
#include "ue_wrap/core/log.h"

#include <cstdarg>
#include <cstdio>

void ue_wrap::log::Write(Level lvl, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (lvl == Level::Error) {
        std::vfprintf(stderr, fmt, ap);
        std::fputc('\n', stderr);
    } else {
        std::vprintf(fmt, ap);
        std::fputc('\n', stdout);
    }
    va_end(ap);
}

int main() {
    return coop::net::SendRateControl::RunSelftest() ? 0 : 1;
}
