#ifndef TERMINAL_GUARD_HPP
#define TERMINAL_GUARD_HPP

/*
 * =============================================================================
 * Echo suppression while high is painting the terminal
 * =============================================================================
 *
 * The spinner, streamed answers and ghost text all write to stdout/stderr
 * continuously. With ECHO on, anything the user types meanwhile is echoed by
 * the tty straight into that output - a stray Enter lands in the middle of an
 * answer and breaks the layout (and can even split a line mid-escape).
 *
 * EchoGuard turns ECHO off for as long as it exists and restores the previous
 * settings when the last guard goes away. Guards nest, so overlapping users
 * (a spinner inside a streamed reply) are safe.
 *
 * It is deliberately cheap: no allocation, one tcgetattr/tcsetattr pair per
 * outermost scope, and nothing at all when stdin is not a terminal.
 */
class EchoGuard {
public:
    EchoGuard();
    ~EchoGuard();

    EchoGuard(const EchoGuard&) = delete;
    EchoGuard& operator=(const EchoGuard&) = delete;

private:
    bool active_ = false;   // true only for the outermost guard
};

#endif