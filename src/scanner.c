#include "tree_sitter/array.h"
#include "tree_sitter/parser.h"

#include <assert.h>
#include <string.h>
#include <wctype.h>

enum TokenType {
    HEREDOC_START,
    SIMPLE_HEREDOC_BODY,
    HEREDOC_BODY_BEGINNING,
    HEREDOC_CONTENT,
    HEREDOC_END,
    FILE_DESCRIPTOR,
    EMPTY_VALUE,
    CONCAT,
    VARIABLE_NAME,
    TEST_OPERATOR,
    REGEX,
    REGEX_NO_SLASH,
    REGEX_NO_SPACE,
    EXPANSION_WORD,
    EXTGLOB_PATTERN,
    BARE_DOLLAR,
    BRACE_START,
    IMMEDIATE_DOUBLE_HASH,
    EXTERNAL_EXPANSION_SYM_HASH,
    EXTERNAL_EXPANSION_SYM_BANG,
    EXTERNAL_EXPANSION_SYM_EQUAL,
    CLOSING_BRACE,
    CLOSING_BRACKET,
    HEREDOC_ARROW,
    HEREDOC_ARROW_DASH,
    NEWLINE,
    OPENING_PAREN,
    ESAC,
    LONE_SIGN,
    EXTGLOB_TAIL,
    HEREDOC_START_NEXT,
    HEREDOC_NEWLINE,
    HEREDOC_NEXT_NEWLINE,
    DEFERRED_HEREDOC_START,
    HEREDOC_DONE,
    ERROR_RECOVERY,
};

typedef Array(char) String;

typedef struct {
    bool is_raw;
    bool started;
    bool allows_indent;
    // A later redirect of a command that already has one: its body follows the earlier ones.
    bool is_queued;
    // The body was read before the command holding the redirect had ended.
    bool is_deferred;
    String delimiter;
    String current_leading_word;
} Heredoc;

#define heredoc_new()                                                                                                  \
    {                                                                                                                  \
        .is_raw = false,                                                                                               \
        .started = false,                                                                                              \
        .allows_indent = false,                                                                                        \
        .is_queued = false,                                                                                            \
        .is_deferred = false,                                                                                          \
        .delimiter = array_new(),                                                                                      \
        .current_leading_word = array_new(),                                                                           \
    };

typedef struct {
    uint8_t last_glob_paren_depth;
    bool ext_was_in_double_quote;
    bool ext_saw_outside_quote;
    // The newline that ends a line with a heredoc still to be read was just returned.
    bool saw_terminator;
    // Bodies read early whose redirects have not been closed yet.
    uint8_t deferred_done;
    Array(Heredoc) heredocs;
} Scanner;

static inline void advance(TSLexer *lexer) { lexer->advance(lexer, false); }

static inline void skip(TSLexer *lexer) { lexer->advance(lexer, true); }

static inline bool in_error_recovery(const bool *valid_symbols) { return valid_symbols[ERROR_RECOVERY]; }

static inline void reset_string(String *string) {
    if (string->size > 0) {
        memset(string->contents, 0, string->size);
        array_clear(string);
    }
}

static inline void reset_heredoc(Heredoc *heredoc) {
    heredoc->is_queued = false;
    heredoc->is_deferred = false;
    heredoc->is_raw = false;
    heredoc->started = false;
    heredoc->allows_indent = false;
    reset_string(&heredoc->delimiter);
}

static inline void delete_heredoc(Heredoc *heredoc) {
    array_delete(&heredoc->current_leading_word);
    array_delete(&heredoc->delimiter);
}

// Frees and drops every heredoc past the first `count`.
static inline void truncate_heredocs(Scanner *scanner, uint32_t count) {
    while (scanner->heredocs.size > count) {
        delete_heredoc(array_back(&scanner->heredocs));
        (void)array_pop(&scanner->heredocs);
    }
}

static inline void reset(Scanner *scanner) {
    scanner->last_glob_paren_depth = 0;
    scanner->ext_was_in_double_quote = false;
    scanner->ext_saw_outside_quote = false;
    scanner->saw_terminator = false;
    scanner->deferred_done = 0;
    truncate_heredocs(scanner, 0);
}

// Drops the heredoc whose body has just ended.
static inline void finish_heredoc(Scanner *scanner) {
    Heredoc *heredoc = array_back(&scanner->heredocs);
    if (heredoc->is_deferred && !heredoc->is_queued && scanner->deferred_done < UINT8_MAX) {
        scanner->deferred_done++;
    }
    truncate_heredocs(scanner, scanner->heredocs.size - 1);
}

// Moves the newest heredoc behind the others of its command: bodies come in the order of the redirects.
static inline void queue_heredoc(Scanner *scanner) {
    Heredoc heredoc = array_pop(&scanner->heredocs);
    uint32_t index = scanner->heredocs.size;
    if (index > 0) {
        index--;
        while (index > 0 && scanner->heredocs.contents[index - 1].is_queued) {
            index--;
        }
        heredoc.is_queued = true;
    }
    array_insert(&scanner->heredocs, index, heredoc);
}

static inline uint32_t serialized_size(const Scanner *scanner) {
    uint32_t size = 6;
    for (uint32_t i = 0; i < scanner->heredocs.size; i++) {
        size += 5 + sizeof(uint32_t) + scanner->heredocs.contents[i].delimiter.size;
    }
    return size;
}

static unsigned serialize(Scanner *scanner, char *buffer) {
    uint32_t size = 0;

    // The scanner never accepts a heredoc that would not fit, so this is a guard only.
    if (serialized_size(scanner) > TREE_SITTER_SERIALIZATION_BUFFER_SIZE) {
        return 0;
    }

    buffer[size++] = (char)scanner->last_glob_paren_depth;
    buffer[size++] = (char)scanner->ext_was_in_double_quote;
    buffer[size++] = (char)scanner->ext_saw_outside_quote;
    buffer[size++] = (char)scanner->saw_terminator;
    buffer[size++] = (char)scanner->deferred_done;
    buffer[size++] = (char)scanner->heredocs.size;

    for (uint32_t i = 0; i < scanner->heredocs.size; i++) {
        Heredoc *heredoc = array_get(&scanner->heredocs, i);
        buffer[size++] = (char)heredoc->is_raw;
        buffer[size++] = (char)heredoc->started;
        buffer[size++] = (char)heredoc->allows_indent;
        buffer[size++] = (char)heredoc->is_queued;
        buffer[size++] = (char)heredoc->is_deferred;

        memcpy(&buffer[size], &heredoc->delimiter.size, sizeof(uint32_t));
        size += sizeof(uint32_t);
        if (heredoc->delimiter.size > 0) {
            memcpy(&buffer[size], heredoc->delimiter.contents, heredoc->delimiter.size);
            size += heredoc->delimiter.size;
        }
    }
    return size;
}

static void deserialize(Scanner *scanner, const char *buffer, unsigned length) {
    if (length == 0) {
        reset(scanner);
    } else {
        uint32_t size = 0;
        scanner->last_glob_paren_depth = buffer[size++];
        scanner->ext_was_in_double_quote = buffer[size++];
        scanner->ext_saw_outside_quote = buffer[size++];
        scanner->saw_terminator = buffer[size++];
        scanner->deferred_done = buffer[size++];
        uint32_t heredoc_count = (unsigned char)buffer[size++];
        truncate_heredocs(scanner, heredoc_count);
        for (uint32_t i = 0; i < heredoc_count; i++) {
            Heredoc *heredoc = NULL;
            if (i < scanner->heredocs.size) {
                heredoc = array_get(&scanner->heredocs, i);
            } else {
                Heredoc new_heredoc = heredoc_new();
                array_push(&scanner->heredocs, new_heredoc);
                heredoc = array_back(&scanner->heredocs);
            }

            heredoc->is_raw = buffer[size++];
            heredoc->started = buffer[size++];
            heredoc->allows_indent = buffer[size++];
            heredoc->is_queued = buffer[size++];
            heredoc->is_deferred = buffer[size++];

            memcpy(&heredoc->delimiter.size, &buffer[size], sizeof(uint32_t));
            size += sizeof(uint32_t);
            array_reserve(&heredoc->delimiter, heredoc->delimiter.size);

            if (heredoc->delimiter.size > 0) {
                memcpy(heredoc->delimiter.contents, &buffer[size], heredoc->delimiter.size);
                size += heredoc->delimiter.size;
            }
        }
        assert(size == length);
    }
}

/**
 * Consume a "word" in POSIX parlance, and returns it unquoted.
 *
 * This is an approximate implementation that doesn't deal with any
 * POSIX-mandated substitution, and assumes the default value for
 * IFS.
 */
static inline bool is_metacharacter(int32_t c) {
    return c == '|' || c == '&' || c == ';' || c == '(' || c == ')' || c == '<' || c == '>';
}

// Encodes a code point as UTF-8 and returns its length.
static inline uint32_t encode_utf8(int32_t c, char *out) {
    if (c < 0x80) {
        out[0] = (char)c;
        return 1;
    }
    if (c < 0x800) {
        out[0] = (char)(0xC0 | (c >> 6));
        out[1] = (char)(0x80 | (c & 0x3F));
        return 2;
    }
    if (c < 0x10000) {
        out[0] = (char)(0xE0 | (c >> 12));
        out[1] = (char)(0x80 | ((c >> 6) & 0x3F));
        out[2] = (char)(0x80 | (c & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | ((c >> 18) & 0x07));
    out[1] = (char)(0x80 | ((c >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((c >> 6) & 0x3F));
    out[3] = (char)(0x80 | (c & 0x3F));
    return 4;
}

static inline void push_utf8(String *string, int32_t c) {
    char bytes[4];
    uint32_t length = encode_utf8(c, bytes);
    for (uint32_t i = 0; i < length; i++) {
        array_push(string, bytes[i]);
    }
}

static inline bool is_double_quote_escapable(int32_t c) {
    return c == '$' || c == '`' || c == '"' || c == '\\';
}

/**
 * Scans a heredoc delimiter word, performing quote removal into
 * `unquoted_word`. Quotes may start and end anywhere in the word (`E'OF'`,
 * `'A'"B"C`), and a metacharacter only ends the word outside quotes.
 * `quoted` is set when any part of the word is quoted or escaped.
 */
static bool advance_word(TSLexer *lexer, String *unquoted_word, bool *quoted) {
    bool empty = true;
    int32_t quote = 0;

    while (lexer->lookahead) {
        int32_t c = lexer->lookahead;
        if (quote) {
            if (c == quote) {
                // A closed quote is a word even when it is empty: `<<''`.
                empty = false;
                quote = 0;
                advance(lexer);
                continue;
            }
            if (c == '\r' || c == '\n') {
                break;
            }
            if (quote == '"' && c == '\\') {
                advance(lexer);
                if (!lexer->lookahead) {
                    return false;
                }
                if (lexer->lookahead == '\n') {
                    advance(lexer);
                    continue;
                }
                if (!is_double_quote_escapable(lexer->lookahead)) {
                    array_push(unquoted_word, '\\');
                }
            }
        } else {
            if (iswspace(c) || is_metacharacter(c)) {
                break;
            }
            if (c == '\'' || c == '"') {
                quote = c;
                *quoted = true;
                advance(lexer);
                continue;
            }
            if (c == '\\') {
                advance(lexer);
                if (!lexer->lookahead) {
                    return false;
                }
                if (lexer->lookahead == '\n') {
                    advance(lexer);
                    continue;
                }
                *quoted = true;
            }
        }
        empty = false;
        push_utf8(unquoted_word, lexer->lookahead);
        advance(lexer);
    }
    array_push(unquoted_word, '\0');

    return !empty;
}

static inline bool scan_bare_dollar(TSLexer *lexer) {
    while (iswspace(lexer->lookahead) && lexer->lookahead != '\n' && !lexer->eof(lexer)) {
        skip(lexer);
    }

    if (lexer->lookahead == '$') {
        advance(lexer);
        lexer->result_symbol = BARE_DOLLAR;
        lexer->mark_end(lexer);
        return iswspace(lexer->lookahead) || lexer->eof(lexer) || lexer->lookahead == '\"';
    }

    return false;
}

static bool scan_heredoc_start(Heredoc *heredoc, TSLexer *lexer) {
    while (iswspace(lexer->lookahead)) {
        skip(lexer);
    }

    lexer->result_symbol = HEREDOC_START;
    heredoc->is_raw = false;

    bool found_delimiter = advance_word(lexer, &heredoc->delimiter, &heredoc->is_raw);
    if (!found_delimiter) {
        reset_string(&heredoc->delimiter);
        return false;
    }
    return found_delimiter;
}

static bool scan_heredoc_end_identifier(Heredoc *heredoc, TSLexer *lexer) {
    reset_string(&heredoc->current_leading_word);
    // Scan the first 'n' characters on this line, to see if they match the
    // heredoc delimiter
    while (lexer->lookahead != '\0' && lexer->lookahead != '\n') {
        char bytes[4];
        uint32_t length = encode_utf8(lexer->lookahead, bytes);
        uint32_t offset = heredoc->current_leading_word.size;
        // The last byte of the delimiter is its terminator.
        if (offset + length >= heredoc->delimiter.size ||
            memcmp(&heredoc->delimiter.contents[offset], bytes, length) != 0) {
            break;
        }
        push_utf8(&heredoc->current_leading_word, lexer->lookahead);
        advance(lexer);
    }
    array_push(&heredoc->current_leading_word, '\0');
    if (heredoc->delimiter.size == 0) {
        return false;
    }
    if (heredoc->delimiter.size == 1) {
        // An empty delimiter (`<<''`) ends the heredoc at the first empty line.
        return lexer->lookahead == '\n' || lexer->lookahead == '\r' || lexer->lookahead == '\0';
    }
    if (strcmp(heredoc->current_leading_word.contents, heredoc->delimiter.contents) != 0) {
        return false;
    }
    // The delimiter must be the whole line: a body line that merely starts with
    // the delimiter text (`Err(x)` under `<<'E'`, `EOF2` under `<<EOF`) is content.
    // A `)` or a backtick may follow: it closes the substitution the heredoc is nested in.
    return lexer->lookahead == '\n' || lexer->lookahead == '\r' || lexer->lookahead == '\0' ||
           lexer->lookahead == ')' || lexer->lookahead == '`';
}

static bool scan_heredoc_content(Scanner *scanner, TSLexer *lexer, enum TokenType middle_type,
                                 enum TokenType end_type) {
    bool did_advance = false;
    Heredoc *heredoc = array_back(&scanner->heredocs);

    for (;;) {
        switch (lexer->lookahead) {
            case '\0': {
                if (lexer->eof(lexer) && did_advance) {
                    reset_heredoc(heredoc);
                    lexer->result_symbol = end_type;
                    return true;
                }
                return false;
            }

            case '\\': {
                did_advance = true;
                advance(lexer);
                advance(lexer);
                break;
            }

            case '$': {
                if (heredoc->is_raw) {
                    did_advance = true;
                    advance(lexer);
                    break;
                }
                if (did_advance) {
                    lexer->mark_end(lexer);
                    lexer->result_symbol = middle_type;
                    heredoc->started = true;
                    advance(lexer);
                    if (iswalnum(lexer->lookahead) ||
                        lexer->lookahead == '{' || lexer->lookahead == '(' ||
                        lexer->lookahead == '$' ||
                        lexer->lookahead == '*' || lexer->lookahead == '@' ||
                        lexer->lookahead == '?' || lexer->lookahead == '!' ||
                        lexer->lookahead == '#' || lexer->lookahead == '-' ||
                        lexer->lookahead == '_') {
                        return true;
                    }
                    break;
                }
                if (middle_type == HEREDOC_BODY_BEGINNING && lexer->get_column(lexer) == 0) {
                    lexer->result_symbol = middle_type;
                    heredoc->started = true;
                    return true;
                }
                return false;
            }

            case '\n': {
                if (!did_advance) {
                    skip(lexer);
                } else {
                    advance(lexer);
                }
                did_advance = true;
                if (heredoc->allows_indent) {
                    while (iswspace(lexer->lookahead)) {
                        advance(lexer);
                    }
                }
                lexer->result_symbol = heredoc->started ? middle_type : end_type;
                lexer->mark_end(lexer);
                if (scan_heredoc_end_identifier(heredoc, lexer)) {
                    if (lexer->result_symbol == HEREDOC_END) {
                        finish_heredoc(scanner);
                    }
                    return true;
                }
                break;
            }

            default: {
                if (lexer->get_column(lexer) == 0) {
                    // an alternative is to check the starting column of the
                    // heredoc body and track that statefully
                    while (iswspace(lexer->lookahead)) {
                        if (did_advance) {
                            advance(lexer);
                        } else {
                            skip(lexer);
                        }
                    }
                    if (end_type != SIMPLE_HEREDOC_BODY) {
                        lexer->result_symbol = middle_type;
                        if (scan_heredoc_end_identifier(heredoc, lexer)) {
                            return true;
                        }
                    }
                    if (end_type == SIMPLE_HEREDOC_BODY) {
                        lexer->result_symbol = end_type;
                        lexer->mark_end(lexer);
                        if (scan_heredoc_end_identifier(heredoc, lexer)) {
                            return true;
                        }
                    }
                }
                did_advance = true;
                advance(lexer);
                break;
            }
        }
    }
}

// The rest of a glob pattern after a quoted or expanded part, up to whitespace, a quote, an expansion or an unmatched
// `)` or `|`, where it starts with a character no extglob pattern starts with: `]*` in `[!"$set"]*)`, `/*` in `*/"$dir"/*)`.
static bool scan_extglob_tail(TSLexer *lexer) {
    bool advanced = false;
    uint32_t depth = 0;
    while (!lexer->eof(lexer)) {
        int32_t c = lexer->lookahead;
        if (iswspace(c) || c == '"' || c == '\'' || c == '$' || c == '`' || c == ';' || c == '&' || c == '<' ||
            c == '>' || ((c == ')' || c == '|') && depth == 0)) {
            break;
        }
        if (c == '(') {
            depth++;
        } else if (c == ')') {
            depth--;
        } else if (c == '\\') {
            advance(lexer);
            if (lexer->eof(lexer) || lexer->lookahead == '\r' || lexer->lookahead == '\n') {
                return false;
            }
        }
        advance(lexer);
        advanced = true;
    }
    lexer->result_symbol = EXTGLOB_TAIL;
    return advanced && depth == 0;
}

// Whether the text behind a `;` closes the construct the command is in, so that nothing on this line belongs to the
// redirect any more.
static bool scan_closing_word(TSLexer *lexer) {
    // `;;` and `;&` end a case item.
    if (lexer->lookahead == ';' || lexer->lookahead == '&') {
        return true;
    }
    static const char *const words[] = {"then", "do", "}", "fi", "done", "else", "elif", "esac"};
    while (lexer->lookahead == ' ' || lexer->lookahead == '\t') {
        advance(lexer);
    }
    char word[6];
    size_t length = 0;
    while (length + 1 < sizeof(word) && (iswalpha(lexer->lookahead) || lexer->lookahead == '}')) {
        word[length++] = (char)lexer->lookahead;
        advance(lexer);
    }
    word[length] = '\0';
    if (iswalnum(lexer->lookahead) || lexer->lookahead == '_') {
        return false;
    }
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        if (strcmp(word, words[i]) == 0) {
            return true;
        }
    }
    return false;
}

static inline bool emit(TSLexer *lexer, enum TokenType type, bool *handled) {
    lexer->result_symbol = type;
    *handled = true;
    return true;
}

// The newlines and zero-width marks around heredoc bodies that are not the plain one behind a command line. Sets
// `handled` when the result is final. Otherwise only blanks may have been skipped, which `skipped` reports.
static bool scan_heredoc_layout(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols, bool *handled,
                                bool *skipped) {
    Heredoc *heredoc = scanner->heredocs.size > 0 ? array_back(&scanner->heredocs) : NULL;
    bool pending = heredoc && !heredoc->started && heredoc->delimiter.size > 0;
    bool body_due = valid_symbols[HEREDOC_BODY_BEGINNING] || valid_symbols[SIMPLE_HEREDOC_BODY];

    // The terminator of the line has been read: the body starts here.
    if (pending && scanner->saw_terminator && valid_symbols[DEFERRED_HEREDOC_START]) {
        scanner->saw_terminator = false;
        heredoc->is_deferred = true;
        lexer->mark_end(lexer);
        return emit(lexer, DEFERRED_HEREDOC_START, handled);
    }

    bool closing = pending && valid_symbols[HEREDOC_DONE];
    bool done = !pending && valid_symbols[HEREDOC_DONE] && scanner->deferred_done > 0;
    // A `<<` on the next line is the start of the body, not another redirect of this command.
    bool arrow = pending && valid_symbols[HEREDOC_NEWLINE] && valid_symbols[HEREDOC_ARROW];
    bool newline_matters = pending && !body_due && !valid_symbols[HEREDOC_NEWLINE];
    if (!closing && !done && !arrow && !newline_matters) {
        return false;
    }
    int32_t c = lexer->lookahead;
    if (!(c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ';' || c == ')' || c == '`' || lexer->eof(lexer))) {
        return false;
    }
    while (lexer->lookahead == ' ' || lexer->lookahead == '\t' || lexer->lookahead == '\r') {
        skip(lexer);
        *skipped = true;
    }
    c = lexer->lookahead;

    if (arrow && c == '\n') {
        *handled = true;
        return false;
    }
    if (done && (c == '\n' || c == ';' || c == ')' || c == '`' || lexer->eof(lexer))) {
        scanner->deferred_done--;
        lexer->mark_end(lexer);
        return emit(lexer, HEREDOC_DONE, handled);
    }
    // `if cat <<EOF; then`: the redirect ends here and the body follows the line.
    if (closing && c == ';') {
        lexer->mark_end(lexer);
        advance(lexer);
        *handled = true;
        if (!scan_closing_word(lexer)) {
            return false;
        }
        lexer->result_symbol = HEREDOC_DONE;
        return true;
    }
    if (!newline_matters || c != '\n') {
        return false;
    }

    if (heredoc->is_queued && valid_symbols[HEREDOC_NEXT_NEWLINE]) {
        advance(lexer);
        lexer->mark_end(lexer);
        heredoc->is_queued = false;
        return emit(lexer, HEREDOC_NEXT_NEWLINE, handled);
    }
    // Where the newline ends a command, it is read as that and the body starts behind it.
    if (valid_symbols[NEWLINE]) {
        advance(lexer);
        lexer->mark_end(lexer);
        scanner->saw_terminator = true;
        return emit(lexer, NEWLINE, handled);
    }
    // Where a command or a case pattern may start, as behind `{`, `then` or `;;`, and so not inside a quoted string.
    if ((valid_symbols[VARIABLE_NAME] || valid_symbols[ESAC]) && valid_symbols[DEFERRED_HEREDOC_START]) {
        advance(lexer);
        lexer->mark_end(lexer);
        heredoc->is_deferred = true;
        return emit(lexer, DEFERRED_HEREDOC_START, handled);
    }
    return false;
}

static bool scan(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols) {
    bool remaining[ERROR_RECOVERY + 1];

    // only where no extglob pattern can start: the rest is handled below
    if (valid_symbols[EXTGLOB_TAIL] && !in_error_recovery(valid_symbols) &&
        (lexer->lookahead == ']' || lexer->lookahead == '/' || lexer->lookahead == '_' || iswdigit(lexer->lookahead))) {
        return scan_extglob_tail(lexer);
    }

    if (valid_symbols[CONCAT] && !in_error_recovery(valid_symbols)) {
        if (!(lexer->lookahead == 0 || iswspace(lexer->lookahead) || lexer->lookahead == '>' ||
              lexer->lookahead == '<' ||
              ((lexer->lookahead == ')' || lexer->lookahead == '(') && !valid_symbols[CLOSING_BRACE]) ||
              (lexer->lookahead == ';' && !valid_symbols[CLOSING_BRACE]) || lexer->lookahead == '&' ||
              lexer->lookahead == '|' ||
              (lexer->lookahead == '}' && valid_symbols[CLOSING_BRACE]) ||
              (lexer->lookahead == ']' && valid_symbols[CLOSING_BRACKET]))) {
            lexer->result_symbol = CONCAT;
            // So for a`b`, we want to return a concat. We check if the
            // 2nd backtick has whitespace after it, and if it does we
            // return concat.
            if (lexer->lookahead == '`') {
                lexer->mark_end(lexer);
                advance(lexer);
                // a backtick before a line end or a separator closes the substitution it is in
                if (lexer->lookahead == '\n' || lexer->lookahead == ';' || lexer->lookahead == ')') {
                    return false;
                }
                while (lexer->lookahead != '`' && !lexer->eof(lexer)) {
                    advance(lexer);
                }
                if (lexer->eof(lexer)) {
                    return false;
                }
                if (lexer->lookahead == '`') {
                    advance(lexer);
                }
                return iswspace(lexer->lookahead) || lexer->eof(lexer);
            }
            // strings w/ expansions that contains escaped quotes or
            // backslashes need this to return a concat
            if (lexer->lookahead == '\\') {
                lexer->mark_end(lexer);
                advance(lexer);
                if (lexer->lookahead == '"' || lexer->lookahead == '\'' || lexer->lookahead == '\\' ||
                    lexer->lookahead == '`') {
                    return true;
                }
                if (lexer->eof(lexer)) {
                    return false;
                }
            } else {
                return true;
            }
        }
        if (iswspace(lexer->lookahead) && valid_symbols[CLOSING_BRACE] && !valid_symbols[EXPANSION_WORD] &&
            !valid_symbols[NEWLINE]) {
            lexer->result_symbol = CONCAT;
            return true;
        }
    }

    if (valid_symbols[IMMEDIATE_DOUBLE_HASH] && !in_error_recovery(valid_symbols)) {
        // advance two # and ensure not } after
        if (lexer->lookahead == '#') {
            lexer->mark_end(lexer);
            advance(lexer);
            if (lexer->lookahead == '#') {
                advance(lexer);
                if (lexer->lookahead != '}') {
                    lexer->result_symbol = IMMEDIATE_DOUBLE_HASH;
                    lexer->mark_end(lexer);
                    return true;
                }
            }
        }
    }

    if (valid_symbols[EXTERNAL_EXPANSION_SYM_HASH] && !in_error_recovery(valid_symbols)) {
        if (lexer->lookahead == '#' || lexer->lookahead == '=' || lexer->lookahead == '!') {
            lexer->result_symbol = lexer->lookahead == '#'   ? EXTERNAL_EXPANSION_SYM_HASH
                                   : lexer->lookahead == '!' ? EXTERNAL_EXPANSION_SYM_BANG
                                                             : EXTERNAL_EXPANSION_SYM_EQUAL;
            advance(lexer);
            lexer->mark_end(lexer);
            while (lexer->lookahead == '#' || lexer->lookahead == '=' || lexer->lookahead == '!') {
                advance(lexer);
            }
            while (iswspace(lexer->lookahead)) {
                skip(lexer);
            }
            if (lexer->lookahead == '}') {
                return true;
            }
            return false;
        }
    }

    if (valid_symbols[EMPTY_VALUE]) {
        if (iswspace(lexer->lookahead) || lexer->eof(lexer) || lexer->lookahead == ';' || lexer->lookahead == '&') {
            lexer->result_symbol = EMPTY_VALUE;
            return true;
        }
        // `name=<<EOF`: a redirect follows the empty value. `name=<(cmd)` does not.
        if (lexer->lookahead == '<') {
            lexer->mark_end(lexer);
            advance(lexer);
            if (lexer->lookahead != '<') {
                return false;
            }
            lexer->result_symbol = EMPTY_VALUE;
            return true;
        }
    }

    if (!in_error_recovery(valid_symbols) && (scanner->heredocs.size > 0 || scanner->deferred_done > 0)) {
        bool handled = false;
        bool skipped = false;
        bool result = scan_heredoc_layout(scanner, lexer, valid_symbols, &handled, &skipped);
        if (handled) {
            return result;
        }
        if (skipped) {
            // Nothing that sticks to the previous token can follow blanks.
            memcpy(remaining, valid_symbols, sizeof(remaining));
            remaining[CONCAT] = remaining[IMMEDIATE_DOUBLE_HASH] = remaining[EMPTY_VALUE] = false;
            valid_symbols = remaining;
        }
    }

    if ((valid_symbols[HEREDOC_BODY_BEGINNING] || valid_symbols[SIMPLE_HEREDOC_BODY]) && scanner->heredocs.size > 0 &&
        !array_back(&scanner->heredocs)->started && !in_error_recovery(valid_symbols)) {
        return scan_heredoc_content(scanner, lexer, HEREDOC_BODY_BEGINNING, SIMPLE_HEREDOC_BODY);
    }

    if (valid_symbols[HEREDOC_END] && scanner->heredocs.size > 0) {
        Heredoc *heredoc = array_back(&scanner->heredocs);
        if (scan_heredoc_end_identifier(heredoc, lexer)) {
            finish_heredoc(scanner);
            lexer->result_symbol = HEREDOC_END;
            return true;
        }
    }

    if (valid_symbols[HEREDOC_CONTENT] && scanner->heredocs.size > 0 && array_back(&scanner->heredocs)->started &&
        !in_error_recovery(valid_symbols)) {
        return scan_heredoc_content(scanner, lexer, HEREDOC_CONTENT, HEREDOC_END);
    }

    bool next = valid_symbols[HEREDOC_START_NEXT];
    if ((valid_symbols[HEREDOC_START] || next) && !in_error_recovery(valid_symbols) && scanner->heredocs.size > 0) {
        if (!scan_heredoc_start(array_back(&scanner->heredocs), lexer)) {
            return false;
        }
        if (next) {
            lexer->result_symbol = HEREDOC_START_NEXT;
            queue_heredoc(scanner);
        }
        return serialized_size(scanner) <= TREE_SITTER_SERIALIZATION_BUFFER_SIZE;
    }

    if (valid_symbols[TEST_OPERATOR] && !valid_symbols[EXPANSION_WORD]) {
        while (iswspace(lexer->lookahead) && lexer->lookahead != '\n') {
            skip(lexer);
        }

        if (lexer->lookahead == '\\') {
            if (valid_symbols[EXTGLOB_PATTERN]) {
                goto extglob_pattern;
            }
            if (valid_symbols[REGEX_NO_SPACE]) {
                goto regex;
            }
            skip(lexer);

            if (lexer->eof(lexer)) {
                return false;
            }

            if (lexer->lookahead == '\r') {
                skip(lexer);
                if (lexer->lookahead == '\n') {
                    skip(lexer);
                }
            } else if (lexer->lookahead == '\n') {
                skip(lexer);
            } else {
                return false;
            }

            while (iswspace(lexer->lookahead)) {
                skip(lexer);
            }
        }

        if (lexer->lookahead == '\n' && !valid_symbols[NEWLINE]) {
            skip(lexer);

            while (iswspace(lexer->lookahead)) {
                skip(lexer);
            }
        }

        if (lexer->lookahead == '-') {
            advance(lexer);

            bool advanced_once = false;
            while (iswalpha(lexer->lookahead)) {
                advanced_once = true;
                advance(lexer);
            }

            // `[ "$x" = - ]`: a `-` or `--` right before the closing bracket is a word
            if (!advanced_once && valid_symbols[LONE_SIGN] && !valid_symbols[EXTGLOB_PATTERN] &&
                !in_error_recovery(valid_symbols) &&
                (lexer->lookahead == '-' || iswspace(lexer->lookahead))) {
                if (lexer->lookahead == '-') {
                    advance(lexer);
                }
                if (!iswspace(lexer->lookahead)) {
                    return false;
                }
                lexer->mark_end(lexer);
                while (lexer->lookahead == ' ' || lexer->lookahead == '\t') {
                    advance(lexer);
                }
                lexer->result_symbol = LONE_SIGN;
                return lexer->lookahead == ']';
            }

            if (iswspace(lexer->lookahead) && advanced_once) {
                lexer->mark_end(lexer);
                advance(lexer);
                if (lexer->lookahead == '}' && valid_symbols[CLOSING_BRACE]) {
                    if (valid_symbols[EXPANSION_WORD]) {
                        lexer->mark_end(lexer);
                        lexer->result_symbol = EXPANSION_WORD;
                        return true;
                    }
                    return false;
                }
                lexer->result_symbol = TEST_OPERATOR;
                return true;
            }
            if (iswspace(lexer->lookahead) && valid_symbols[EXTGLOB_PATTERN]) {
                lexer->result_symbol = EXTGLOB_PATTERN;
                return true;
            }
        }

        if (valid_symbols[BARE_DOLLAR] && !in_error_recovery(valid_symbols) && scan_bare_dollar(lexer)) {
            return true;
        }
    }

    if ((valid_symbols[VARIABLE_NAME] || valid_symbols[FILE_DESCRIPTOR] || valid_symbols[HEREDOC_ARROW]) &&
        !valid_symbols[REGEX_NO_SLASH] && !in_error_recovery(valid_symbols)) {
        for (;;) {
            if ((lexer->lookahead == ' ' || lexer->lookahead == '\t' || lexer->lookahead == '\r' ||
                 (lexer->lookahead == '\n' && !valid_symbols[NEWLINE])) &&
                !valid_symbols[EXPANSION_WORD]) {
                skip(lexer);
            } else if (lexer->lookahead == '\\') {
                skip(lexer);

                if (lexer->eof(lexer)) {
                    lexer->mark_end(lexer);
                    lexer->result_symbol = VARIABLE_NAME;
                    return true;
                }

                if (lexer->lookahead == '\r') {
                    skip(lexer);
                }
                if (lexer->lookahead == '\n') {
                    skip(lexer);
                } else {
                    if (lexer->lookahead == '\\' && valid_symbols[EXPANSION_WORD]) {
                        goto expansion_word;
                    }
                    return false;
                }
            } else {
                break;
            }
        }

        // no '*', '@', '?', '-', '$', '0', '_'
        if (!valid_symbols[EXPANSION_WORD] &&
            (lexer->lookahead == '*' || lexer->lookahead == '@' || lexer->lookahead == '?' || lexer->lookahead == '-' ||
             lexer->lookahead == '0' || lexer->lookahead == '_')) {
            lexer->mark_end(lexer);
            advance(lexer);
            if (lexer->lookahead == '=' || lexer->lookahead == '[' || lexer->lookahead == ':' ||
                lexer->lookahead == '-' || lexer->lookahead == '%' || lexer->lookahead == '#' ||
                lexer->lookahead == '/') {
                return false;
            }
            if (valid_symbols[EXTGLOB_PATTERN] && iswspace(lexer->lookahead)) {
                lexer->mark_end(lexer);
                lexer->result_symbol = EXTGLOB_PATTERN;
                return true;
            }
        }

        if (valid_symbols[HEREDOC_ARROW] && lexer->lookahead == '<') {
            advance(lexer);
            if (lexer->lookahead == '<') {
                advance(lexer);
                if (serialized_size(scanner) + 5 + sizeof(uint32_t) > TREE_SITTER_SERIALIZATION_BUFFER_SIZE) {
                    return false;
                }
                if (lexer->lookahead == '-') {
                    advance(lexer);
                    Heredoc heredoc = heredoc_new();
                    heredoc.allows_indent = true;
                    array_push(&scanner->heredocs, heredoc);
                    lexer->result_symbol = HEREDOC_ARROW_DASH;
                } else if (lexer->lookahead == '<' || lexer->lookahead == '=') {
                    return false;
                } else {
                    Heredoc heredoc = heredoc_new();
                    array_push(&scanner->heredocs, heredoc);
                    lexer->result_symbol = HEREDOC_ARROW;
                }
                return true;
            }
            return false;
        }

        bool is_number = true;
        if (iswdigit(lexer->lookahead)) {
            advance(lexer);
        } else if (iswalpha(lexer->lookahead) || lexer->lookahead == '_') {
            is_number = false;
            advance(lexer);
        } else {
            if (lexer->lookahead == '{') {
                if (valid_symbols[EXPANSION_WORD]) {
                    advance(lexer);
                    if (lexer->lookahead != '}') {
                        return false;
                    }
                    lexer->mark_end(lexer);
                    lexer->result_symbol = EXPANSION_WORD;
                    return true;
                }
                goto brace_start;
            }
            if (valid_symbols[EXPANSION_WORD]) {
                goto expansion_word;
            }
            if (valid_symbols[EXTGLOB_PATTERN]) {
                goto extglob_pattern;
            }
            return false;
        }

        for (;;) {
            if (iswdigit(lexer->lookahead)) {
                advance(lexer);
            } else if (iswalpha(lexer->lookahead) || lexer->lookahead == '_') {
                is_number = false;
                advance(lexer);
            } else {
                break;
            }
        }

        // `;`, `<` and `>` are literal characters inside `${...}`, e.g. `${v//a/b;c}`, `${v:-a>=1}`
        if (valid_symbols[EXPANSION_WORD] &&
            (lexer->lookahead == ';' || lexer->lookahead == '<' || lexer->lookahead == '>')) {
            goto expansion_word;
        }

        if (is_number && valid_symbols[FILE_DESCRIPTOR] && (lexer->lookahead == '>' || lexer->lookahead == '<')) {
            lexer->result_symbol = FILE_DESCRIPTOR;
            return true;
        }

        if (valid_symbols[VARIABLE_NAME]) {
            if (lexer->lookahead == '+') {
                lexer->mark_end(lexer);
                advance(lexer);
                if (lexer->lookahead == '=' || lexer->lookahead == ':' || valid_symbols[CLOSING_BRACE]) {
                    lexer->result_symbol = VARIABLE_NAME;
                    return true;
                }
                return false;
            }
            if (lexer->lookahead == '/') {
                return false;
            }
            if (lexer->lookahead == '=' || lexer->lookahead == '[' ||
                (lexer->lookahead == ':' && !valid_symbols[CLOSING_BRACE] &&
                 !valid_symbols[OPENING_PAREN]) || // TODO(amaanq): more cases for regular word chars but not variable
                                                   // names for function words, only handling : for now? #235
                lexer->lookahead == '%' ||
                (lexer->lookahead == '#' && !is_number) || lexer->lookahead == '@' ||
                (lexer->lookahead == '-' && valid_symbols[CLOSING_BRACE])) {
                lexer->mark_end(lexer);
                lexer->result_symbol = VARIABLE_NAME;
                return true;
            }

            if (lexer->lookahead == '?') {
                lexer->mark_end(lexer);
                advance(lexer);
                lexer->result_symbol = VARIABLE_NAME;
                return iswalpha(lexer->lookahead);
            }
        }

        return false;
    }

    if (valid_symbols[BARE_DOLLAR] && !in_error_recovery(valid_symbols) && scan_bare_dollar(lexer)) {
        return true;
    }

regex:
    if ((valid_symbols[REGEX] || valid_symbols[REGEX_NO_SLASH] || valid_symbols[REGEX_NO_SPACE]) &&
        !in_error_recovery(valid_symbols)) {
        if (valid_symbols[REGEX] || valid_symbols[REGEX_NO_SPACE]) {
            while (iswspace(lexer->lookahead)) {
                skip(lexer);
            }
        }

        if ((lexer->lookahead != '"' && lexer->lookahead != '\'') ||
            ((lexer->lookahead == '$' || lexer->lookahead == '\'') && valid_symbols[REGEX_NO_SLASH]) ||
            (lexer->lookahead == '\'' && valid_symbols[REGEX_NO_SPACE])) {
            typedef struct {
                bool done;
                bool advanced_once;
                bool found_non_alnumdollarunderdash;
                bool last_was_escape;
                bool in_single_quote;
                bool in_double_quote;
                bool last_was_dollar;
                uint32_t paren_depth;
                uint32_t bracket_depth;
                uint32_t brace_depth;
            } State;

            if (lexer->lookahead == '$' && valid_symbols[REGEX_NO_SLASH]) {
                lexer->mark_end(lexer);
                advance(lexer);
                if (lexer->lookahead == '(') {
                    return false;
                }
            }

            lexer->mark_end(lexer);

            State state = {false, false, false, false, false, false, false, 0, 0, 0};
            while (!state.done) {
                if (state.in_single_quote) {
                    if (lexer->lookahead == '\'') {
                        state.in_single_quote = false;
                        advance(lexer);
                        lexer->mark_end(lexer);
                    }
                }
                switch (lexer->lookahead) {
                    case '\\':
                        state.last_was_escape = !state.last_was_escape;
                        break;
                    case '\0':
                        return false;
                    case '(':
                        state.paren_depth++;
                        state.last_was_escape = false;
                        break;
                    case '[':
                        state.bracket_depth++;
                        state.last_was_escape = false;
                        break;
                    case '{':
                        // Inside `${...}` only a nested `${` opens a brace pair.
                        if (!state.last_was_escape && (!valid_symbols[CLOSING_BRACE] || state.last_was_dollar)) {
                            state.brace_depth++;
                        }
                        state.last_was_escape = false;
                        break;
                    case ')':
                        if (state.paren_depth == 0) {
                            // `[[ (a =~ x) ]]`: the group's `)` ends the pattern
                            if (valid_symbols[REGEX_NO_SPACE] && state.advanced_once) {
                                lexer->mark_end(lexer);
                            }
                            state.done = true;
                        }
                        state.paren_depth--;
                        state.last_was_escape = false;
                        break;
                    case ']':
                        // A lone `]` is a literal character inside `${...}`.
                        if (state.bracket_depth > 0) {
                            state.bracket_depth--;
                        } else if (!valid_symbols[CLOSING_BRACE]) {
                            state.done = true;
                        }
                        state.last_was_escape = false;
                        break;
                    case '}':
                        if (state.brace_depth == 0) {
                            state.done = true;
                        }
                        state.brace_depth--;
                        state.last_was_escape = false;
                        break;
                    case '\'':
                        // Enter or exit a single-quoted string.
                        state.in_single_quote = !state.in_single_quote;
                        advance(lexer);
                        state.advanced_once = true;
                        state.last_was_escape = false;
                        continue;
                    case '"':
                        // Track double quotes so that spaces inside them stay part of
                        // the pattern. The quote itself is consumed like any other character.
                        if (!state.last_was_escape && !state.in_single_quote) {
                            state.in_double_quote = !state.in_double_quote;
                        }
                        state.last_was_escape = false;
                        break;
                    default:
                        state.last_was_escape = false;
                        break;
                }

                state.last_was_dollar = lexer->lookahead == '$';

                if (!state.done) {
                    if (valid_symbols[REGEX]) {
                        bool was_space = !state.in_single_quote && !state.in_double_quote && iswspace(lexer->lookahead);
                        advance(lexer);
                        state.advanced_once = true;
                        if (!was_space || state.paren_depth > 0) {
                            lexer->mark_end(lexer);
                        }
                    } else if (valid_symbols[REGEX_NO_SLASH]) {
                        if (lexer->lookahead == '/') {
                            lexer->mark_end(lexer);
                            lexer->result_symbol = REGEX_NO_SLASH;
                            return state.advanced_once;
                        }
                        if (lexer->lookahead == '\\') {
                            advance(lexer);
                            state.advanced_once = true;
                            if (!lexer->eof(lexer) && lexer->lookahead != '[' && lexer->lookahead != '/') {
                                advance(lexer);
                                lexer->mark_end(lexer);
                            }
                        } else {
                            bool was_space = !state.in_single_quote && !state.in_double_quote && iswspace(lexer->lookahead);
                            advance(lexer);
                            state.advanced_once = true;
                            if (!was_space) {
                                lexer->mark_end(lexer);
                            }
                        }
                    } else if (valid_symbols[REGEX_NO_SPACE]) {
                        if (lexer->lookahead == '\\') {
                            state.found_non_alnumdollarunderdash = true;
                            advance(lexer);
                            if (!lexer->eof(lexer)) {
                                advance(lexer);
                            }
                        } else if (lexer->lookahead == '$') {
                            lexer->mark_end(lexer);
                            advance(lexer);
                            // do not parse a command
                            // substitution
                            if (lexer->lookahead == '(') {
                                return false;
                            }
                            // end $ always means regex, e.g.
                            // 99999999$
                            if (iswspace(lexer->lookahead)) {
                                lexer->result_symbol = REGEX_NO_SPACE;
                                lexer->mark_end(lexer);
                                return true;
                            }
                        } else {
                            bool was_space = !state.in_single_quote && !state.in_double_quote && iswspace(lexer->lookahead);
                            if (was_space && state.paren_depth == 0) {
                                lexer->mark_end(lexer);
                                lexer->result_symbol = REGEX_NO_SPACE;
                                return state.found_non_alnumdollarunderdash;
                            }
                            if (!iswalnum(lexer->lookahead) && lexer->lookahead != '$' && lexer->lookahead != '-' &&
                                lexer->lookahead != '_') {
                                state.found_non_alnumdollarunderdash = true;
                            }
                            advance(lexer);
                            state.advanced_once = true;
                        }
                    }
                }
            }

            lexer->result_symbol = valid_symbols[REGEX_NO_SLASH]   ? REGEX_NO_SLASH
                                   : valid_symbols[REGEX_NO_SPACE] ? REGEX_NO_SPACE
                                                                   : REGEX;
            if (valid_symbols[REGEX] && !state.advanced_once) {
                return false;
            }
            return true;
        }
    }

extglob_pattern:
    if (valid_symbols[EXTGLOB_PATTERN] && !in_error_recovery(valid_symbols)) {
        // first skip ws, then check for ? * + @ !
        while (iswspace(lexer->lookahead)) {
            skip(lexer);
        }

        if (lexer->lookahead == '?' || lexer->lookahead == '*' || lexer->lookahead == '+' || lexer->lookahead == '@' ||
            lexer->lookahead == '!' || lexer->lookahead == '-' || lexer->lookahead == ')' || lexer->lookahead == '\\' ||
            lexer->lookahead == '.' || lexer->lookahead == '[' || (iswalpha(lexer->lookahead))) {
            if (lexer->lookahead == '\\') {
                advance(lexer);
                if ((iswspace(lexer->lookahead) || lexer->lookahead == '"') && lexer->lookahead != '\r' &&
                    lexer->lookahead != '\n') {
                    advance(lexer);
                } else {
                    return false;
                }
            }

            if (lexer->lookahead == ')' && scanner->last_glob_paren_depth == 0) {
                lexer->mark_end(lexer);
                advance(lexer);

                if (iswspace(lexer->lookahead)) {
                    return false;
                }
            }

            lexer->mark_end(lexer);
            bool was_non_alpha = !iswalpha(lexer->lookahead);
            if (lexer->lookahead != '[') {
                // no esac
                if (lexer->lookahead == 'e') {
                    lexer->mark_end(lexer);
                    advance(lexer);
                    if (lexer->lookahead == 's') {
                        advance(lexer);
                        if (lexer->lookahead == 'a') {
                            advance(lexer);
                            if (lexer->lookahead == 'c') {
                                advance(lexer);
                                if (iswspace(lexer->lookahead)) {
                                    return false;
                                }
                            }
                        }
                    }
                } else {
                    advance(lexer);
                }
            }

            // -\w is just a word, find something else special
            if (lexer->lookahead == '-') {
                lexer->mark_end(lexer);
                advance(lexer);
                while (iswalnum(lexer->lookahead)) {
                    advance(lexer);
                }

                if (lexer->lookahead == ')' || lexer->lookahead == '\\' || lexer->lookahead == '.') {
                    return false;
                }
                lexer->mark_end(lexer);
            }

            // case item -) or *)
            if (lexer->lookahead == ')' && scanner->last_glob_paren_depth == 0) {
                lexer->mark_end(lexer);
                advance(lexer);
                if (iswspace(lexer->lookahead)) {
                    lexer->result_symbol = EXTGLOB_PATTERN;
                    return was_non_alpha;
                }
            }

            if (iswspace(lexer->lookahead)) {
                lexer->mark_end(lexer);
                lexer->result_symbol = EXTGLOB_PATTERN;
                scanner->last_glob_paren_depth = 0;
                return true;
            }

            if (lexer->lookahead == '$') {
                lexer->mark_end(lexer);
                advance(lexer);
                if (lexer->lookahead == '{' || lexer->lookahead == '(') {
                    lexer->result_symbol = EXTGLOB_PATTERN;
                    return true;
                }
            }

            if (lexer->lookahead == '|') {
                lexer->mark_end(lexer);
                advance(lexer);
                lexer->result_symbol = EXTGLOB_PATTERN;
                return true;
            }

            // `*.@(a|b)`: a `.` alone leaves the pattern a plain word
            if (lexer->lookahead == '.') {
                advance(lexer);
                if (lexer->lookahead != '@' && lexer->lookahead != '+' && lexer->lookahead != '!') {
                    return false;
                }
            }

            if (!iswalnum(lexer->lookahead) && lexer->lookahead != '(' && lexer->lookahead != '"' &&
                lexer->lookahead != '[' && lexer->lookahead != '?' && lexer->lookahead != '/' &&
                lexer->lookahead != '\\' && lexer->lookahead != '_' && lexer->lookahead != '*' &&
                lexer->lookahead != '@' && lexer->lookahead != '+' && lexer->lookahead != '!') {
                return false;
            }

            typedef struct {
                bool done;
                bool saw_non_alphadot;
                uint32_t paren_depth;
                uint32_t bracket_depth;
                uint32_t brace_depth;
            } State;

            State state = {false, was_non_alpha, scanner->last_glob_paren_depth, 0, 0};
            while (!state.done) {
                switch (lexer->lookahead) {
                    case '\0':
                        return false;
                    case '(':
                        state.paren_depth++;
                        break;
                    case '[':
                        state.bracket_depth++;
                        break;
                    case '{':
                        state.brace_depth++;
                        break;
                    case ')':
                        if (state.paren_depth == 0) {
                            state.done = true;
                        }
                        state.paren_depth--;
                        break;
                    case ']':
                        if (state.bracket_depth == 0) {
                            state.done = true;
                        }
                        state.bracket_depth--;
                        break;
                    case '}':
                        if (state.brace_depth == 0) {
                            state.done = true;
                        }
                        state.brace_depth--;
                        break;
                }

                if (lexer->lookahead == '|') {
                    lexer->mark_end(lexer);
                    advance(lexer);
                    if (state.paren_depth == 0 && state.bracket_depth == 0 && state.brace_depth == 0) {
                        lexer->result_symbol = EXTGLOB_PATTERN;
                        return true;
                    }
                    // the character after `|` may open a bracket: count it
                    lexer->mark_end(lexer);
                    continue;
                }

                if (!state.done) {
                    bool was_space = iswspace(lexer->lookahead);
                    if (lexer->lookahead == '$') {
                        lexer->mark_end(lexer);
                        if (!iswalpha(lexer->lookahead) && lexer->lookahead != '.' && lexer->lookahead != '\\') {
                            state.saw_non_alphadot = true;
                        }
                        advance(lexer);
                        if (lexer->lookahead == '(' || lexer->lookahead == '{') {
                            lexer->result_symbol = EXTGLOB_PATTERN;
                            scanner->last_glob_paren_depth = state.paren_depth;
                            return state.saw_non_alphadot;
                        }
                    }
                    if (was_space) {
                        lexer->mark_end(lexer);
                        lexer->result_symbol = EXTGLOB_PATTERN;
                        scanner->last_glob_paren_depth = 0;
                        return state.saw_non_alphadot;
                    }
                    if (lexer->lookahead == '"') {
                        lexer->mark_end(lexer);
                        lexer->result_symbol = EXTGLOB_PATTERN;
                        scanner->last_glob_paren_depth = 0;
                        return state.saw_non_alphadot;
                    }
                    if (lexer->lookahead == '\\') {
                        if (!iswalpha(lexer->lookahead) && lexer->lookahead != '.' && lexer->lookahead != '\\') {
                            state.saw_non_alphadot = true;
                        }
                        advance(lexer);
                        // an escaped character neither opens nor closes anything
                        if (!lexer->eof(lexer) && lexer->lookahead != '\r' && lexer->lookahead != '\n') {
                            advance(lexer);
                        }
                    } else {
                        if (!iswalpha(lexer->lookahead) && lexer->lookahead != '.' && lexer->lookahead != '\\') {
                            state.saw_non_alphadot = true;
                        }
                        advance(lexer);
                    }
                    if (!was_space) {
                        lexer->mark_end(lexer);
                    }
                }
            }

            lexer->result_symbol = EXTGLOB_PATTERN;
            scanner->last_glob_paren_depth = 0;
            return state.saw_non_alphadot;
        }
        scanner->last_glob_paren_depth = 0;

        return false;
    }

expansion_word:
    if (valid_symbols[EXPANSION_WORD] && !in_error_recovery(valid_symbols)) {
        bool advanced_once = false;
        bool advance_once_space = false;
        for (;;) {
            if (lexer->lookahead == '\\') {
                advance(lexer);
                if (lexer->eof(lexer)) {
                    return false;
                }
                advance(lexer);
                advanced_once = true;
                continue;
            }
            if (lexer->lookahead == '\"') {
                return false;
            }
            if (lexer->lookahead == '$') {
                lexer->mark_end(lexer);
                advance(lexer);
                if (lexer->lookahead == '{' || lexer->lookahead == '(' || lexer->lookahead == '\'' ||
                    iswalnum(lexer->lookahead)) {
                    lexer->result_symbol = EXPANSION_WORD;
                    return advanced_once;
                }
                advanced_once = true;
            }

            if (lexer->lookahead == '}') {
                lexer->mark_end(lexer);
                lexer->result_symbol = EXPANSION_WORD;
                return advanced_once || advance_once_space;
            }

            if (lexer->lookahead == '(' && !(advanced_once || advance_once_space)) {
                lexer->mark_end(lexer);
                advance(lexer);
                while (lexer->lookahead != ')' && !lexer->eof(lexer)) {
                    // if we find a $( or ${ assume this is valid and is
                    // a garbage concatenation of some weird word + an
                    // expansion
                    // I wonder where this can fail
                    if (lexer->lookahead == '$') {
                        lexer->mark_end(lexer);
                        advance(lexer);
                        if (lexer->lookahead == '{' || lexer->lookahead == '(' || lexer->lookahead == '\'' ||
                            iswalnum(lexer->lookahead)) {
                            lexer->result_symbol = EXPANSION_WORD;
                            return advanced_once;
                        }
                        advanced_once = true;
                    } else {
                        advanced_once = advanced_once || !iswspace(lexer->lookahead);
                        advance_once_space = advance_once_space || iswspace(lexer->lookahead);
                        advance(lexer);
                    }
                }
                lexer->mark_end(lexer);
                if (lexer->lookahead == ')') {
                    advanced_once = true;
                    advance(lexer);
                    lexer->mark_end(lexer);
                    if (lexer->lookahead == '}') {
                        return false;
                    }
                } else {
                    return false;
                }
            }

            if (lexer->lookahead == '\'') {
                return false;
            }

            if (lexer->eof(lexer)) {
                return false;
            }
            advanced_once = advanced_once || !iswspace(lexer->lookahead);
            advance_once_space = advance_once_space || iswspace(lexer->lookahead);
            advance(lexer);
        }
    }

brace_start:
    if (valid_symbols[BRACE_START] && !in_error_recovery(valid_symbols)) {
        while (iswspace(lexer->lookahead)) {
            skip(lexer);
        }

        if (lexer->lookahead != '{') {
            return false;
        }

        advance(lexer);
        lexer->mark_end(lexer);

        while (iswdigit(lexer->lookahead)) {
            advance(lexer);
        }

        if (lexer->lookahead != '.') {
            return false;
        }
        advance(lexer);

        if (lexer->lookahead != '.') {
            return false;
        }
        advance(lexer);

        while (iswdigit(lexer->lookahead)) {
            advance(lexer);
        }

        if (lexer->lookahead != '}') {
            return false;
        }

        lexer->result_symbol = BRACE_START;
        return true;
    }

    return false;
}

void *tree_sitter_bash_external_scanner_create(void) {
    Scanner *scanner = calloc(1, sizeof(Scanner));
    array_init(&scanner->heredocs);
    return scanner;
}

bool tree_sitter_bash_external_scanner_scan(void *payload, TSLexer *lexer, const bool *valid_symbols) {
    Scanner *scanner = (Scanner *)payload;
    return scan(scanner, lexer, valid_symbols);
}

unsigned tree_sitter_bash_external_scanner_serialize(void *payload, char *state) {
    Scanner *scanner = (Scanner *)payload;
    return serialize(scanner, state);
}

void tree_sitter_bash_external_scanner_deserialize(void *payload, const char *state, unsigned length) {
    Scanner *scanner = (Scanner *)payload;
    deserialize(scanner, state, length);
}

void tree_sitter_bash_external_scanner_destroy(void *payload) {
    Scanner *scanner = (Scanner *)payload;
    truncate_heredocs(scanner, 0);
    array_delete(&scanner->heredocs);
    free(scanner);
}
