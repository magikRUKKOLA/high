#include "terminal_guard.hpp"

#include <termios.h>
#include <unistd.h>

namespace {

// Nesting depth and the settings to restore once it drops back to zero.
int g_depth = 0;
struct termios g_saved;

} // namespace

EchoGuard::EchoGuard() {
    if (!isatty(STDIN_FILENO)) return;

    if (g_depth++ == 0) {
        if (tcgetattr(STDIN_FILENO, &g_saved) != 0) {
            --g_depth;
            return;
        }
        struct termios tio = g_saved;
        // ECHO off is the point; ICANON goes with it so a typed newline is
        // not held back and delivered later either.
        tio.c_lflag &= ~(ECHO | ICANON);
        if (tcsetattr(STDIN_FILENO, TCSANOW, &tio) != 0) {
            --g_depth;
            return;
        }
    }
    active_ = true;
}

EchoGuard::~EchoGuard() {
    if (!active_) return;
    if (--g_depth == 0)
        tcsetattr(STDIN_FILENO, TCSANOW, &g_saved);
}