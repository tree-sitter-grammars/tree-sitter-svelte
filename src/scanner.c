#include "tag.h"
#include "tree_sitter/array.h"
#include "tree_sitter/parser.h"

#include <wctype.h>

enum TokenType {
    START_TAG_NAME,
    SCRIPT_START_TAG_NAME,
    STYLE_START_TAG_NAME,
    END_TAG_NAME,
    ERRONEOUS_END_TAG_NAME,
    SELF_CLOSING_TAG_DELIMITER,
    IMPLICIT_END_TAG,
    RAW_TEXT,
    COMMENT,
    SVELTE_RAW_TEXT,
    SVELTE_RAW_TEXT_EACH,
    SVELTE_RAW_TEXT_SNIPPET_ARGUMENTS,
    AT,
    HASH,
    SLASH,
    COLON,
};

typedef struct {
    Array(Tag) tags;
} Scanner;

static inline void advance(TSLexer *lexer) { lexer->advance(lexer, false); }

static inline void skip(TSLexer *lexer) { lexer->advance(lexer, true); }

// Tags that do not fit in the buffer are only counted.
static unsigned serialize(Scanner *scanner, char *buffer) {
    uint16_t tag_count = scanner->tags.size > UINT16_MAX ? UINT16_MAX : scanner->tags.size;
    uint16_t serialized_tag_count = 0;
    unsigned size = 2 * sizeof(uint16_t);

    for (; serialized_tag_count < tag_count; serialized_tag_count++) {
        Tag tag = scanner->tags.contents[serialized_tag_count];
        unsigned tag_size = tag.type == CUSTOM ? 1 + sizeof(tag.name_hash) : 1;
        if (size + tag_size > TREE_SITTER_SERIALIZATION_BUFFER_SIZE) {
            break;
        }
        buffer[size] = (char)tag.type;
        memcpy(&buffer[size + 1], &tag.name_hash, tag_size - 1);
        size += tag_size;
    }

    memcpy(&buffer[0], &serialized_tag_count, sizeof(uint16_t));
    memcpy(&buffer[sizeof(uint16_t)], &tag_count, sizeof(uint16_t));
    return size;
}

static void deserialize(Scanner *scanner, const char *buffer, unsigned length) {
    array_clear(&scanner->tags);
    if (length == 0) {
        return;
    }

    uint16_t serialized_tag_count, tag_count;
    memcpy(&serialized_tag_count, &buffer[0], sizeof(uint16_t));
    memcpy(&tag_count, &buffer[sizeof(uint16_t)], sizeof(uint16_t));
    unsigned size = 2 * sizeof(uint16_t);

    array_reserve(&scanner->tags, tag_count);
    for (unsigned i = 0; i < tag_count; i++) {
        Tag tag = {END_, 0};
        if (i < serialized_tag_count) {
            tag.type = (TagType)(uint8_t)buffer[size++];
            if (tag.type == CUSTOM) {
                memcpy(&tag.name_hash, &buffer[size], sizeof(tag.name_hash));
                size += sizeof(tag.name_hash);
            }
        }
        array_push(&scanner->tags, tag);
    }
}

static inline bool is_letter(int32_t c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }

static inline bool is_tag_name_char(int32_t c) {
    return is_letter(c) || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == ':' || c >= 0x80;
}

// Returns a tag of type END_ if there is no tag name. Unlike in HTML, case
// matters: `<link>` is an HTML element, but `<Link>` is a component.
static Tag scan_tag_name(TSLexer *lexer) {
    Tag tag = {END_, 0};
    if (!is_letter(lexer->lookahead)) {
        return tag;
    }

    char name[sizeof(TAG_TYPES_BY_TAG_NAME[0].tag_name)] = {0};
    uint32_t hash = 2166136261u; // FNV-1a
    unsigned length = 0;
    for (; is_tag_name_char(lexer->lookahead); length++) {
        int32_t c = lexer->lookahead;
        if (length < sizeof(name)) {
            name[length] = c < 0x80 ? (char)c : '?';
        }
        hash = (hash ^ (uint32_t)c) * 16777619u;
        advance(lexer);
    }

    tag.type = length < sizeof(name) ? tag_type_for_name(name) : CUSTOM;
    if (tag.type == CUSTOM) {
        tag.name_hash = hash;
    }
    return tag;
}

static bool scan_comment(TSLexer *lexer) {
    for (int i = 0; i < 2; i++) {
        if (lexer->lookahead != '-') {
            return false;
        }
        advance(lexer);
    }

    // The opening dashes count: `<!-->` is a complete comment.
    unsigned dashes = 2;
    while (!lexer->eof(lexer)) {
        int32_t c = lexer->lookahead;
        advance(lexer);
        if (c == '>' && dashes >= 2) {
            lexer->result_symbol = COMMENT;
            lexer->mark_end(lexer);
            return true;
        }
        dashes = c == '-' ? dashes + 1 : 0;
    }
    return false;
}

static bool scan_javascript_template_string(TSLexer *lexer);

static bool scan_javascript_quoted_string(TSLexer *lexer, int32_t delimiter);

// After consuming a forward slash and seeing an asterisk immediately after it,
// call this function to advance the lexer to the end of the JavaScript block
// comment.
static bool scan_javascript_block_comment(TSLexer *lexer) {
    if (lexer->lookahead != '*') {
        return false;
    }
    advance(lexer);
    while (lexer->lookahead) {
        switch (lexer->lookahead) {
            case '*':
                advance(lexer);
                if (lexer->lookahead == '/') {
                    advance(lexer);
                    return true;
                }
                break;
            default:
                advance(lexer);
        }
    }
    return false;
}

// After consuming a forward slash and seeing another forward slash immediately
// after it, call this function to advance the lexer to the end of the
// JavaScript line comment.
static bool scan_javascript_line_comment(TSLexer *lexer) {
    if (lexer->lookahead != '/') {
        return false;
    }
    advance(lexer);
    while (lexer->lookahead) {
        switch (lexer->lookahead) {
            case '\n':
            case '\r':
                advance(lexer);
                return true;
            default:
                advance(lexer);
        }
    }
    return false;
}

// When you see a `{` in front of you in a JavaScript context, call this
// function to scan through until the next balanced (unescaped) brace.
static bool scan_javascript_balanced_brace(TSLexer *lexer) {
    if (lexer->lookahead != '{') {
        return false;
    }
    uint8_t brace_level = 0;
    advance(lexer);
    while (lexer->lookahead) {
        switch (lexer->lookahead) {
            case '`':
                scan_javascript_template_string(lexer);
                break;
            case '\\':
                // Escape character. Advance twice.
                advance(lexer);
                advance(lexer);
                break;
            case '\'':
            case '"':
                scan_javascript_quoted_string(lexer, lexer->lookahead);
                break;
            case '{':
                brace_level++;
                advance(lexer);
                break;
            case '}':
                advance(lexer);
                if (brace_level == 0) {
                    return true;
                }
                brace_level--;
                break;
            default:
                advance(lexer);
        }
    }
    return false;
}

// When you see a single or double quote that starts a string, call this
// function to scan through until the end of the quoted string.
static bool scan_javascript_quoted_string(TSLexer *lexer, int32_t delimiter) {
    if (lexer->lookahead != delimiter) {
        return false;
    }
    advance(lexer);
    while (lexer->lookahead) {
        switch (lexer->lookahead) {
            case '\\':
                // Escape character. Advance again.
                advance(lexer);
                advance(lexer);
                break;
            default:
                if (lexer->lookahead == delimiter) {
                    advance(lexer);
                    return true;
                }
                advance(lexer);
        }
    }
    return false;
}

// When you see a backtick in a JavaScript context, call this function to scan
// through until the end of the template string.
static bool scan_javascript_template_string(TSLexer *lexer) {
    if (lexer->lookahead != '`') {
        return false;
    }
    advance(lexer);
    while (lexer->lookahead) {
        switch (lexer->lookahead) {
            case '$':
                advance(lexer);
                if (lexer->lookahead == '{') {
                    scan_javascript_balanced_brace(lexer);
                }
                break;
            case '\\':
                // Escape character. Advance again.
                advance(lexer);
                advance(lexer);
                break;
            case '`':
                advance(lexer);
                return true;
            default:
                advance(lexer);
        }
    }
    return false;
}

static bool scan_raw_text(Scanner *scanner, TSLexer *lexer) {
    if (scanner->tags.size == 0) {
        return false;
    }

    bool has_text = false;
    lexer->result_symbol = RAW_TEXT;
    while (!lexer->eof(lexer)) {
        if (lexer->lookahead != '<') {
            advance(lexer);
        } else {
            lexer->mark_end(lexer);
            advance(lexer);
            if (lexer->lookahead == '/') {
                advance(lexer);
                Tag tag = scan_tag_name(lexer);
                if (tag_eq(array_back(&scanner->tags), &tag) &&
                    (iswspace(lexer->lookahead) || lexer->lookahead == '/' || lexer->lookahead == '>')) {
                    return has_text;
                }
            }
        }
        has_text = true;
    }
    lexer->mark_end(lexer);
    return has_text;
}

// Like `scan_svelte_raw_text`, but designed to operate inside the parentheses
// of a `#snippet` definition. Consumes everything until just before the next
// balanced parenthesis.
static bool scan_svelte_raw_text_snippet(TSLexer *lexer) {
    while (iswspace(lexer->lookahead)) {
        skip(lexer);
    }
    lexer->result_symbol = SVELTE_RAW_TEXT_SNIPPET_ARGUMENTS;
    uint8_t paren_level = 0;
    bool advanced_once = false;
    while (!lexer->eof(lexer)) {
        switch (lexer->lookahead) {
            case '/':
                advance(lexer);
                if (lexer->lookahead == '*') {
                    scan_javascript_block_comment(lexer);
                } else if (lexer->lookahead == '/') {
                    scan_javascript_line_comment(lexer);
                }
                break;
            case '\\':
                // Escape mode. Advance again.
                advance(lexer);
                break;
            case '"':
            case '\'':
                // A quoted string is starting. Advance past the end of the
                // closing delimiter.
                scan_javascript_quoted_string(lexer, lexer->lookahead);
                break;
            case '`':
                // A template string is starting. Advance past the end of the
                // closing delimiter.
                scan_javascript_template_string(lexer);
                break;
            case ')':
                if (paren_level == 0) {
                    lexer->mark_end(lexer);
                    return advanced_once;
                }
                advance(lexer);
                paren_level--;
                break;
            case '(':
                advance(lexer);
                paren_level++;
                break;
            default:
                advance(lexer);
                break;
        }
        advanced_once = true;
    }
    return false;
}

static bool scan_svelte_raw_text(TSLexer *lexer, const bool *valid_symbols) {
    while (iswspace(lexer->lookahead)) {
        skip(lexer);
    }

    if ((lexer->lookahead == '@' && valid_symbols[AT]) || (lexer->lookahead == '#' && valid_symbols[HASH]) ||
        (lexer->lookahead == ':' && valid_symbols[COLON])) {
        return false;
    }

    // The presence of a special Svelte sigil disqualifies this as a raw text
    // node. This helps us distinguish those nodes from things like `{:else}`.
    bool has_sigil = lexer->lookahead == '@' || lexer->lookahead == '#' || lexer->lookahead == ':';
    if (has_sigil) {
        return false;
    }

    // Keep track of whether we've advanced even once. If we haven't, then that
    // implies we've encountered `{}``, which isn't a valid `svelte_raw_text`
    // node.
    bool advanced_once = false;

    if (lexer->lookahead == '/' && valid_symbols[SLASH]) {
        advance(lexer);
        if (lexer->lookahead == '*') {
            return scan_javascript_block_comment(lexer);
        }
        if (lexer->lookahead != '/') { // JavaScript comment
            return false;
        }

        advanced_once = true;
    }

    lexer->result_symbol = valid_symbols[SVELTE_RAW_TEXT_EACH] ? SVELTE_RAW_TEXT_EACH : SVELTE_RAW_TEXT;

    uint8_t brace_level = 0;

    // We're searching for a balanced `}`, but along the way we have to
    // consider characters that might put us into contexts for which braces
    // have a different meaning. For instance: a brace inside a comment
    // shouldn't count toward brace balancing, nor should a brace inside of a
    // string.
    while (!lexer->eof(lexer)) {
        switch (lexer->lookahead) {
            case '/':
                advance(lexer);
                advanced_once = true;
                if (lexer->lookahead == '*') {
                    scan_javascript_block_comment(lexer);
                } else if (lexer->lookahead == '/') {
                    scan_javascript_line_comment(lexer);
                }
                break;
            case '\\':
                // Escape mode. Advance again.
                advance(lexer);
                advanced_once = true;
                break;
            case '"':
            case '\'':
                // A quoted string is starting. Advance past the end of the
                // closing delimiter.
                scan_javascript_quoted_string(lexer, lexer->lookahead);
                advanced_once = true;
                break;
            case '`':
                // A template string is starting. Advance past the end of the
                // closing delimiter.
                scan_javascript_template_string(lexer);
                advanced_once = true;
                break;
            case '}':
                if (brace_level == 0) {
                    lexer->mark_end(lexer);
                    return advanced_once;
                }
                advance(lexer);
                brace_level--;
                advanced_once = true;
                break;

            case '{':
                advance(lexer);
                brace_level++;
                advanced_once = true;
                break;

            case 'a':
                if (lexer->result_symbol == SVELTE_RAW_TEXT_EACH) {
                    lexer->mark_end(lexer);
                    advance(lexer);
                    advanced_once = true;
                    if (lexer->lookahead == 's') {
                        advance(lexer);
                        if (iswspace(lexer->lookahead)) {
                            return advanced_once;
                        }
                    }
                } else {
                    advance(lexer);
                    advanced_once = true;
                }
                break;

            default:
                advance(lexer);
                advanced_once = true;
                break;
        }
    }

    return false;
}

static bool close_implicitly(Scanner *scanner, TSLexer *lexer) {
    (void)array_pop(&scanner->tags);
    lexer->result_symbol = IMPLICIT_END_TAG;
    return true;
}

// Leaves the end of the token where the caller marked it.
static bool scan_implicit_end_tag(Scanner *scanner, TSLexer *lexer) {
    if (scanner->tags.size == 0) {
        return false;
    }
    if (lexer->eof(lexer)) {
        return close_implicitly(scanner, lexer);
    }

    const Tag *parent = array_back(&scanner->tags);
    if (lexer->lookahead != '/') {
        Tag tag = scan_tag_name(lexer);
        return tag.type != END_ && !tag_can_contain(parent, &tag) && close_implicitly(scanner, lexer);
    }

    // An end tag also closes all elements inside the one it belongs to.
    advance(lexer);
    Tag tag = scan_tag_name(lexer);
    if (tag.type == END_ || tag_eq(parent, &tag)) {
        return false;
    }
    for (unsigned i = scanner->tags.size - 1; i > 0; i--) {
        if (tag_eq(&scanner->tags.contents[i - 1], &tag)) {
            return close_implicitly(scanner, lexer);
        }
    }
    return false;
}

static bool scan_start_tag_name(Scanner *scanner, TSLexer *lexer) {
    Tag tag = scan_tag_name(lexer);
    if (tag.type == END_) {
        return false;
    }
    array_push(&scanner->tags, tag);
    switch (tag.type) {
        case SCRIPT:
            lexer->result_symbol = SCRIPT_START_TAG_NAME;
            break;
        case STYLE:
            lexer->result_symbol = STYLE_START_TAG_NAME;
            break;
        default:
            lexer->result_symbol = START_TAG_NAME;
            break;
    }
    lexer->mark_end(lexer);
    return true;
}

static bool scan_end_tag_name(Scanner *scanner, TSLexer *lexer) {
    Tag tag = scan_tag_name(lexer);
    if (tag.type == END_) {
        return false;
    }
    if (scanner->tags.size > 0 && tag_eq(array_back(&scanner->tags), &tag)) {
        (void)array_pop(&scanner->tags);
        lexer->result_symbol = END_TAG_NAME;
    } else {
        lexer->result_symbol = ERRONEOUS_END_TAG_NAME;
    }
    lexer->mark_end(lexer);
    return true;
}

static bool scan_self_closing_tag_delimiter(Scanner *scanner, TSLexer *lexer) {
    advance(lexer);
    if (lexer->lookahead != '>' || scanner->tags.size == 0) {
        return false;
    }
    advance(lexer);
    (void)array_pop(&scanner->tags);
    lexer->result_symbol = SELF_CLOSING_TAG_DELIMITER;
    lexer->mark_end(lexer);
    return true;
}

static bool scan(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols) {
    // All symbols are valid during error recovery.
    bool recovering = valid_symbols[RAW_TEXT] && valid_symbols[START_TAG_NAME];

    if (valid_symbols[RAW_TEXT] && !recovering) {
        return scan_raw_text(scanner, lexer);
    }
    if (valid_symbols[SVELTE_RAW_TEXT_SNIPPET_ARGUMENTS] && !recovering) {
        return scan_svelte_raw_text_snippet(lexer);
    }
    if ((valid_symbols[SVELTE_RAW_TEXT] || valid_symbols[SVELTE_RAW_TEXT_EACH]) && !recovering) {
        return scan_svelte_raw_text(lexer, valid_symbols);
    }

    // Implicit end tags go before the whitespace.
    lexer->mark_end(lexer);

    if (valid_symbols[IMPLICIT_END_TAG] && !recovering && scanner->tags.size > 0 &&
        tag_is_void(array_back(&scanner->tags))) {
        return close_implicitly(scanner, lexer);
    }

    while (iswspace(lexer->lookahead)) {
        skip(lexer);
    }

    if (lexer->eof(lexer)) {
        return valid_symbols[IMPLICIT_END_TAG] && scan_implicit_end_tag(scanner, lexer);
    }

    if (lexer->lookahead == '<') {
        advance(lexer);
        if (lexer->lookahead == '!') {
            advance(lexer);
            return valid_symbols[COMMENT] && scan_comment(lexer);
        }
        return valid_symbols[IMPLICIT_END_TAG] && scan_implicit_end_tag(scanner, lexer);
    }

    if (lexer->lookahead == '/') {
        return valid_symbols[SELF_CLOSING_TAG_DELIMITER] && scan_self_closing_tag_delimiter(scanner, lexer);
    }

    if (recovering) {
        return false;
    }
    if (valid_symbols[START_TAG_NAME]) {
        return scan_start_tag_name(scanner, lexer);
    }
    return (valid_symbols[END_TAG_NAME] || valid_symbols[ERRONEOUS_END_TAG_NAME]) &&
           scan_end_tag_name(scanner, lexer);
}

void *tree_sitter_svelte_external_scanner_create() {
    Scanner *scanner = (Scanner *)ts_calloc(1, sizeof(Scanner));
    return scanner;
}

bool tree_sitter_svelte_external_scanner_scan(void *payload, TSLexer *lexer, const bool *valid_symbols) {
    Scanner *scanner = (Scanner *)payload;
    return scan(scanner, lexer, valid_symbols);
}

unsigned tree_sitter_svelte_external_scanner_serialize(void *payload, char *buffer) {
    Scanner *scanner = (Scanner *)payload;
    return serialize(scanner, buffer);
}

void tree_sitter_svelte_external_scanner_deserialize(void *payload, const char *buffer, unsigned length) {
    Scanner *scanner = (Scanner *)payload;
    deserialize(scanner, buffer, length);
}

void tree_sitter_svelte_external_scanner_destroy(void *payload) {
    Scanner *scanner = (Scanner *)payload;
    array_delete(&scanner->tags);
    ts_free(scanner);
}
