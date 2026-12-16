#ifndef UI_MANAGER_HPP
#define UI_MANAGER_HPP

#include "conversation_manager.hpp"
#include <vector>
#include <string>

class UIManager {
public:
    /*
     * Interactive conversation browser.
     *
     * Takes the full (cheap) title index and returns the chosen
     * conversation's title, or an empty string if the user quit.
     *
     * Features:
     *   - Flicker-free rendering: only changed rows are repainted
     *   - vi-style incremental search with '/' (matches highlighted)
     *   - Scrolling viewport over the whole list (not just one page)
     *   - Lazy metadata loading for visible rows only
     *   - 'd' deletes a conversation (with confirmation)
     *
     * The entry vector is taken by value: deleting removes an element, and
     * the caller's copy must not be disturbed.
     */
    static std::string select_conversation_interactive(
        std::vector<ConversationManager::TitleEntry> entries);

    static bool prompt_save_interrupted();

    /*
     * Ask what to do about a conversation whose last message is from the
     * user - nothing answered it yet, so appending would leave two user
     * turns in a row. The message is shown in full first.
     *
     * Without a terminal (piped input/output) this returns Append and never
     * blocks: scripts keep working exactly as before.
     */
    enum class ContinueChoice { Abort, Append, Overwrite };
    static ContinueChoice confirm_continue(const std::string& last_message);
};

#endif