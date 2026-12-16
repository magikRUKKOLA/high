#ifndef ROUTER_WATCH_HPP
#define ROUTER_WATCH_HPP

#include <string>

/*
 * Live view of an llm.lua router (see /var/claude/llm.new).
 *
 *   high --watch [URL]     follow the router: status panel + event stream
 *   high --status [URL]    print one snapshot and exit
 *
 * URL defaults to http://127.0.0.1:8042.
 */
namespace RouterWatch {

struct Options {
    std::string url = "http://127.0.0.1:8042";
    int refresh_ms = 500;      // how often in-flight output is polled
    bool once = false;         // print a single snapshot and exit
    std::string session;       // only follow requests whose client/UA/model
                               // contains this substring (empty = all)
    bool format = true;        // render streamed text like high normally does
};

int run(const Options& opts);

} // namespace RouterWatch

#endif