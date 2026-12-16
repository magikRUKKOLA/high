#include "output_formatter.hpp"
#include "config.hpp"
#include "logger.hpp"
#include "loader.hpp"
#include "common.hpp"
#include <iostream>
#include <algorithm>

static Loader* g_loader = nullptr;

void set_loader_instance(Loader* loader) {
    g_loader = loader;
}

FormatContext::FormatContext() {
    Logger::debug("[OF] FormatContext created");
}

FormatContext::~FormatContext() {
    Logger::debug("[OF] FormatContext destroyed");
}

static std::string debug_ansi(const std::string& s) {
    std::string result;
    for (char c : s) {
        if (c == '\x1b') result += "\\e";
        else if (c == '\n') result += "\\n";
        else if (c == '\r') result += "\\r";
        else result += c;
    }
    return result;
}
// Every content write goes through here so we always know whether the cursor
// is at the start of a line - see FormatContext::at_line_start. Trailing SGR
// sequences follow the newline, so they are skipped when looking back.
static void emit(FormatContext& ctx, const std::string& text) {
    if (!text.empty()) {
        size_t i = text.size();
        while (i > 0 && text[i - 1] == 'm') {
            size_t esc = text.rfind('\x1b', i - 1);
            if (esc == std::string::npos) break;
            bool csi = true;
            for (size_t k = esc + 1; k < i - 1; ++k)
                if (!(text[k] == '[' || text[k] == ';' ||
                      (text[k] >= '0' && text[k] <= '9'))) { csi = false; break; }
            if (!csi) break;
            i = esc;
        }
        // A chunk of nothing but escapes changes nothing.
        if (i > 0) ctx.at_line_start = (text[i - 1] == '\n');
    }
    std::cout << text << std::flush;
}


// Emit the closing fence at its original indent and hand control back to
// whatever encloses it: the parent code block if there is one, otherwise
// markdown. Shared by the CLOSE_FENCE case below and the force-close sweep
// in process_format_buffer's final flush.
static void emit_close_fence(FormatContext& ctx, size_t fence_indent,
                             bool md_enabled, const std::string& theme) {
    if (ctx.highlighter.is_active()) {
        Logger::debug("[OF] >>> ENDING code highlighter");
        std::string remaining = ctx.highlighter.end();
        while (!remaining.empty() && (remaining.back() == '\n' || remaining.back() == '\r'))
            remaining.pop_back();
        if (!remaining.empty()) {
            Logger::debug("[OF] Highlighter end returned %zu bytes", remaining.size());
            emit(ctx, remaining);
        }
    }

    // Print the closing fence on a fresh line (where the ghost text was).
    // Do NOT move up a line with \033[1F - that would leave the ghost text
    // intact on the line below and print the fence on the code line above.
    if (!ctx.at_line_start) std::cout << "\n";
    std::cout << "\033[" << fence_indent + 1 << "G";
    std::cout << "\033[0m```\n" << std::flush;
    ctx.at_line_start = true;

    if (!ctx.code_block_stack.empty()) {
        // Return to enclosing codeblock
        ctx.code_lang = ctx.code_block_stack.back();
        ctx.code_block_stack.pop_back();
        Logger::debug("[OF] >>> RESTARTING enclosing codeblock: lang='%s'", ctx.code_lang.c_str());

        if (!ctx.code_lang.empty() && CodeBlockParser::is_language_supported(ctx.code_lang)) {
            ctx.highlighter.set_simple_mode(false);
            ctx.highlighter.start(ctx.code_lang, theme);
        } else {
            Logger::debug("[OF] Parent block raw/unsupported, leaving highlighter inactive");
        }
    } else {
        // Return to markdown mode
        ctx.code_lang.clear();
        if (md_enabled) {
            Logger::debug("[OF] >>> Restarting md_highlighter");
            ctx.md_highlighter.set_simple_mode(true);
            ctx.md_highlighter.start("", theme);
        }
    }
}
static void clear_ghost_text(FormatContext& ctx) {
    if (!ctx.ghost_active) {
        Logger::debug("[GHOST] clear_ghost_text: not active, skipping");
        return;
    }

    Logger::debug("[GHOST] >>> CLEARING ghost text: lines=%zu, length=%zu", 
                  ctx.ghost_lines);

    if (ctx.ghost_lines > 1) {
        Logger::debug("[GHOST] >>> Moving cursor up %zu lines: \\033[%zuF", 
                     ctx.ghost_lines - 1, ctx.ghost_lines - 1);
        std::cout << "\033[" << (ctx.ghost_lines - 1) << "F";
    } else {
        Logger::debug("[GHOST] >>> Moving to beginning of line: \\r");
        std::cout << "\r";
    }

    std::cout << std::flush;
    // We are back at the start of the line the ghost began on, ready to be
    // overwritten - so a following fence must not push in an extra newline.
    ctx.at_line_start = true;
    Logger::debug("[GHOST] Ghost text cleared");

    ctx.ghost_active = false;
    ctx.ghost_lines = 0;
    ctx.last_rendered_length = 0;
}

static void show_ghost_text(const std::string& text, FormatContext& ctx) {
    if (text.empty()) return;

    size_t term_width = get_terminal_width();

    if (ctx.ghost_active && ctx.last_term_width != term_width) {
        Logger::debug("[GHOST] Terminal width changed, clearing ghost");
        clear_ghost_text(ctx);
    }

    size_t text_width = calculate_display_width_no_ansi(text);
    size_t lines_needed = (text_width + term_width - 1) / term_width;
    if (lines_needed == 0) lines_needed = 1;

    // A ghost taller than the screen cannot be redrawn in place: clearing it
    // means stepping back over its rows, and once a block that tall has
    // scrolled off those moves no longer land on its first row. Skip the
    // inline replace for such lines; the content is drawn when its newline
    // arrives.
    if (!ghost_fits_on_screen(text)) {
        Logger::debug("[GHOST] Ghost taller than the screen - skipping inline replace");
        clear_ghost_text(ctx);   // no-op unless something is still shown
        return;
    }

    if (ctx.ghost_active) {
        Logger::debug("[GHOST] Clearing existing ghost before showing new");
        clear_ghost_text(ctx);
    }

    Logger::debug("[GHOST] >>> SHOWING ghost: %zu bytes, %zu lines", text.size(), lines_needed);
    Logger::debug("[GHOST] Ghost content: '%s'", debug_ansi(text).c_str());
    emit(ctx, text);

    ctx.ghost_active = true;
    ctx.ghost_lines = lines_needed;
    ctx.last_term_width = term_width;
}

void process_format_buffer(const std::string& input,
                          FormatContext& ctx,
                          const std::string& theme,
                          bool is_final) {
    Logger::debug("[OF] ========== process_format_buffer START ==========");
    Logger::debug("[OF] input_len=%zu, is_final=%d, buffer_size=%zu",
                  input.size(), is_final, ctx.parse_buffer.size());
    Logger::debug("[OF] cb_state: type=%d, fence_indent=%zu, at_line_start=%d, depth=%zu",
                  ctx.cb_state.type, ctx.cb_state.fence_indent, ctx.cb_state.at_line_start, ctx.cb_state.depth);
    Logger::debug("[OF] ghost_active=%d, ghost_lines=%zu, last_rendered_length=%zu",
                  ctx.ghost_active, ctx.ghost_lines, ctx.last_rendered_length);
    
    ctx.parse_buffer += expand_tabs(input);
    
    bool preview_enabled = Config::instance().preview_enabled();
    bool md_enabled = Config::instance().markdown_enabled();
    Logger::debug("[OF] md_enabled=%d, preview_enabled=%d", md_enabled, preview_enabled);

    if (preview_enabled && ctx.cb_state.type == CodeBlockParser::State::IN_BLOCK) {
        size_t last_newline = ctx.parse_buffer.rfind('\n');
        std::string current_line = (last_newline == std::string::npos) ? 
                                   ctx.parse_buffer : 
                                   ctx.parse_buffer.substr(last_newline + 1);
        
        if (!current_line.empty()) {
            size_t hash = std::hash<std::string>{}(current_line);
            if (hash != ctx.ghost_hash) {
                Logger::debug("[OF] >>> SHOWING GHOST TEXT: %zu bytes", current_line.size());
                Logger::debug("[OF] Ghost content: '%s'", current_line.c_str());
                show_ghost_text(current_line, ctx);
                ctx.ghost_hash = hash;
                
                if (g_loader) {
                    g_loader->update_color();
                }
            }
        }
    }
    
    bool made_progress = false;

    do {
        made_progress = false;
        auto result = CodeBlockParser::parse_next(ctx.parse_buffer, 0, ctx.cb_state, is_final);

        Logger::debug("[OF] Parse result: type=%d, advance=%zu, lang='%s'",
                     result.type, result.advance_by, result.language.c_str());

        switch (result.type) {
            case CodeBlockParser::ParseResult::OPEN_FENCE_COMPLETE: {
                Logger::debug("[OF] >>> OPEN_FENCE_COMPLETE: lang='%s', indent=%zu, depth=%zu",
                             result.language.c_str(), ctx.cb_state.fence_indent, ctx.cb_state.depth);
                Logger::debug("[OF] Current cursor state: ghost_active=%d, ghost_lines=%zu",
                             ctx.ghost_active, ctx.ghost_lines);
                
                if (ctx.ghost_active) {
                    Logger::debug("[OF] >>> CLEARING ghost text (%zu lines)", ctx.ghost_lines);
                    clear_ghost_text(ctx);
                    ctx.last_rendered_length = 0;
                }
                
                if (md_enabled && ctx.md_highlighter.is_active()) {
                    Logger::debug("[OF] >>> ENDING md_highlighter");
                    std::string remaining = ctx.md_highlighter.end();
                    while (!remaining.empty() && (remaining.back() == '\n' || remaining.back() == '\r'))
                        remaining.pop_back();
                    Logger::debug("[OF] md_highlighter.end() returned %zu bytes: '%s'", 
                                 remaining.size(), debug_ansi(remaining).c_str());
                    if (!remaining.empty()) {
                        Logger::debug("[OF] >>> OUTPUTTING md_highlighter remaining");
                        emit(ctx, remaining);
                    }
                }
                
                if (ctx.highlighter.is_active()) {
                    Logger::debug("[OF] >>> NESTED: ending current highlighter, pushing '%s'", ctx.code_lang.c_str());
                    std::string remaining = ctx.highlighter.end();
                    while (!remaining.empty() && (remaining.back() == '\n' || remaining.back() == '\r'))
                        remaining.pop_back();
                    Logger::debug("[OF] Highlighter end returned %zu bytes", remaining.size());
                    Logger::debug("[OF] Remaining output: '%s'", debug_ansi(remaining.substr(0, std::min(remaining.size(), (size_t)50))).c_str());
                    if (!remaining.empty()) {
                        Logger::debug("[OF] >>> OUTPUTTING remaining highlighted text");
                        emit(ctx, remaining);
                    }
                }
                
                if (ctx.last_rendered_length > 0) {
                    Logger::debug("[OF] >>> CLEARING residue: %zu cols", ctx.last_rendered_length);
                    ctx.md_highlighter.clear_residue(ctx.last_rendered_length);
                    ctx.last_rendered_length = 0;
                }
                
                if (md_enabled && !ctx.md_buffer.empty()) {
                    Logger::debug("[OF] >>> FLUSHING md_buffer: %zu bytes", ctx.md_buffer.size());
                    emit(ctx, ctx.md_buffer);
                    ctx.md_buffer.clear();
                }
                
                // Save parent block language before we overwrite it
                if (ctx.cb_state.depth > 1) {
                    ctx.code_block_stack.push_back(ctx.code_lang);
                    Logger::debug("[OF] >>> PUSHED parent lang='%s' to stack (depth=%zu)",
                                 ctx.code_lang.c_str(), ctx.cb_state.depth);
                }

                ctx.code_lang = result.language;
                // Respect fence_indent so indented code blocks align and overwrite ghost text fully
                std::string fence_line = std::string(ctx.cb_state.fence_indent, ' ') + "```" + ctx.code_lang + "\n";
                Logger::debug("[OF] >>> OUTPUTTING fence: '%s'", debug_ansi(fence_line).c_str());
                emit(ctx, fence_line);
                
                ctx.highlighter.set_simple_mode(false);
                if (!ctx.code_lang.empty() && CodeBlockParser::is_language_supported(ctx.code_lang)) {
                    Logger::debug("[OF] >>> STARTING FORKED highlighter for lang='%s'", ctx.code_lang.c_str());
                    ctx.highlighter.start(ctx.code_lang, theme);
                    Logger::debug("[OF] highlighter.is_active()=%d", ctx.highlighter.is_active());
                } else {
                    Logger::debug("[OF] Raw code block (no lang or unsupported): lang='%s'", 
                                 ctx.code_lang.c_str());
                }
                ctx.parse_buffer.erase(0, result.advance_by);
                made_progress = true;
                break;
            }

            case CodeBlockParser::ParseResult::TEXT_CHUNK: {
                Logger::debug("[OF] >>> TEXT_CHUNK: %zu bytes, in_block=%d, at_line_start=%d",
                             result.content.size(), 
                             ctx.cb_state.type == CodeBlockParser::State::IN_BLOCK,
                             ctx.cb_state.at_line_start);
                Logger::debug("[OF] Content: '%s'", debug_ansi(result.content.substr(0, std::min(result.content.size(), (size_t)50))).c_str());
                
                if (ctx.ghost_active && ctx.cb_state.type == CodeBlockParser::State::IN_BLOCK) {
                    Logger::debug("[OF] >>> CLEARING ghost before codeblock text");
                    clear_ghost_text(ctx);
                    ctx.last_rendered_length = 0;
                }
                
                if (ctx.cb_state.type == CodeBlockParser::State::IN_BLOCK) {
                    if (ctx.highlighter.is_active()) {
                        Logger::debug("[OF] >>> FEEDING %zu bytes to highlighter", result.content.size());
                        Logger::debug("[OF] Highlighter state: is_active=%d", ctx.highlighter.is_active());
                        std::string processed = ctx.highlighter.feed(result.content);
                        Logger::debug("[OF] <<< Highlighter returned %zu bytes", processed.size());
                        Logger::debug("[OF] Highlighted output: '%s'", debug_ansi(processed.substr(0, std::min(processed.size(), (size_t)50))).c_str());
                        if (!processed.empty()) {
                            Logger::debug("[OF] >>> OUTPUTTING highlighted text (%zu bytes)", processed.size());
                            emit(ctx, processed);
                        }
                    } else {
                        Logger::debug("[OF] >>> RAW code block output: %zu bytes", result.content.size());
                        emit(ctx, result.content);
                    }
                } else {
                    if (md_enabled) {
                        Logger::debug("[OF] >>> Markdown mode, using simple highlighter");
                        if (!ctx.md_highlighter.is_active()) {
                            ctx.md_highlighter.set_simple_mode(true);
                            ctx.md_highlighter.start("", theme);
                        }

                        std::string processed = ctx.md_highlighter.feed(result.content);
                        Logger::debug("[OF] <<< md_highlighter returned %zu bytes", processed.size());
                        if (!processed.empty()) {
                            Logger::debug("[OF] >>> OUTPUTTING md_highlighted text");
                            emit(ctx, processed);
                            size_t rendered_width = calculate_display_width_no_ansi(processed);
                            Logger::debug("[OF] rendered_width=%zu, term_width=%zu", 
                                         rendered_width, get_terminal_width());
                            ctx.md_highlighter.clear_residue(rendered_width);
                        }
                        ctx.last_rendered_length = calculate_display_width_no_ansi(processed);
                        Logger::debug("[OF] last_rendered_length updated to %zu", ctx.last_rendered_length);
                    } else {
                        Logger::debug("[OF] >>> Raw output (md disabled): %zu bytes", result.content.size());
                        emit(ctx, result.content);
                        ctx.last_rendered_length = calculate_display_width_no_ansi(result.content);
                    }
                }
                ctx.parse_buffer.erase(0, result.advance_by);
                made_progress = true;
                break;
            }

            case CodeBlockParser::ParseResult::CLOSE_FENCE: {
                Logger::debug("[OF] >>> CLOSE_FENCE: advance=%zu, fence_indent=%zu, depth=%zu",
                             result.advance_by, result.fence_indent, ctx.cb_state.depth);
                
                if (ctx.ghost_active) {
                    Logger::debug("[OF] >>> CLEARING ghost before close fence");
                    clear_ghost_text(ctx);
                    ctx.last_rendered_length = 0;
                }
                
                emit_close_fence(ctx, result.fence_indent, md_enabled, theme);

                ctx.parse_buffer.erase(0, result.advance_by);
                made_progress = true;
                break;
            }

            case CodeBlockParser::ParseResult::NEED_MORE_DATA:
                Logger::debug("[OF] >>> NEED_MORE_DATA");
                break;
        }
    } while (made_progress && !ctx.parse_buffer.empty());

    if (is_final) {
        Logger::debug("[OF] ========== FINAL FLUSH ==========");
        Logger::debug("[OF] buffer_size=%zu, in_block=%d, depth=%zu",
                     ctx.parse_buffer.size(), ctx.cb_state.type == CodeBlockParser::State::IN_BLOCK, ctx.cb_state.depth);
        Logger::debug("[OF] ghost_active=%d, ghost_lines=%zu", ctx.ghost_active, ctx.ghost_lines);
        
        if (ctx.ghost_active) {
            Logger::debug("[OF] >>> CLEARING ghost (final)");
            clear_ghost_text(ctx);
            ctx.last_rendered_length = 0;
        }
        
        if (!ctx.parse_buffer.empty()) {
            Logger::debug("[OF] >>> FLUSHING remaining buffer: %zu bytes", ctx.parse_buffer.size());
            if (ctx.cb_state.type == CodeBlockParser::State::IN_BLOCK) {
                if (ctx.highlighter.is_active()) {
                    std::string processed = ctx.highlighter.feed(ctx.parse_buffer);
                    Logger::debug("[OF] Highlighter returned %zu bytes", processed.size());
                    if (!processed.empty()) {
                        Logger::debug("[OF] >>> OUTPUTTING remaining highlighted");
                        emit(ctx, processed);
                    }
                } else {
                    Logger::debug("[OF] >>> OUTPUTTING remaining raw");
                    emit(ctx, ctx.parse_buffer);
                }
            } else {
                if (md_enabled && ctx.md_highlighter.is_active()) {
                    std::string processed = ctx.md_highlighter.feed(ctx.parse_buffer);
                    Logger::debug("[OF] >>> OUTPUTTING remaining md_highlighted");
                    emit(ctx, processed);
                } else {
                    Logger::debug("[OF] >>> OUTPUTTING remaining raw");
                    emit(ctx, ctx.parse_buffer);
                }
            }
            ctx.parse_buffer.clear();
        }

        // Force-close any remaining nested codeblocks
        while (ctx.cb_state.type == CodeBlockParser::State::IN_BLOCK || ctx.cb_state.depth > 0) {
            Logger::debug("[OF] >>> FORCE CLOSING unclosed codeblock (depth=%zu)", ctx.cb_state.depth);
            emit_close_fence(ctx, ctx.cb_state.fence_indent, md_enabled, theme);

            if (ctx.cb_state.depth > 1) {
                ctx.cb_state.depth--;
                if (!ctx.cb_state.indent_stack.empty()) {
                    ctx.cb_state.indent_stack.pop_back();
                    ctx.cb_state.fence_indent = ctx.cb_state.indent_stack.empty() ? 0 : ctx.cb_state.indent_stack.back();
                }
            } else {
                ctx.cb_state.type = CodeBlockParser::State::NONE;
                ctx.cb_state.fence_indent = 0;
                ctx.cb_state.depth = 0;
                ctx.cb_state.indent_stack.clear();
                ctx.code_lang.clear();
                ctx.code_block_stack.clear();
            }
        }

        if (md_enabled && ctx.md_highlighter.is_active()) {
            Logger::debug("[OF] >>> ENDING md_highlighter (final)");
            std::string remaining = ctx.md_highlighter.end();
            if (!remaining.empty()) {
                Logger::debug("[OF] md_highlighter.end() returned %zu bytes", remaining.size());
                Logger::debug("[OF] >>> OUTPUTTING md_highlighter remaining");
                emit(ctx, remaining);
            }
        }
    }
    
    Logger::debug("[OF] ========== process_format_buffer END ==========");
    Logger::debug("[OF] Final state: ghost_active=%d, ghost_lines=%zu, last_rendered_length=%zu, depth=%zu",
                  ctx.ghost_active, ctx.ghost_lines, ctx.last_rendered_length, ctx.cb_state.depth);
}
