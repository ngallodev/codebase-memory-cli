/* Parse qualified-name suffixes without the tree-sitter extraction runtime. */
#include "callable_sig.h"
#include "callable_sig_internal.h"
#include <string.h>

enum {
    SIG_OPERATOR_LEN = 8, /* strlen("operator") */
    SIG_CONST_LEN = 5,    /* strlen("const") */
    SIG_ARROW_LEN = 2,    /* strlen("=>") */
    SIG_VOLATILE_LEN = 8, /* strlen("volatile") */
    SIG_SCOPE_SEP_LEN = 2,
    SIG_EMPTY_PARAMS_LEN = 2,
};

static const char SIG_OPERATOR_CHARS[] = "+-*/%^&|~!=<>?[]";
static const char SIG_TYPE_OPEN[] = "([<";
static const char SIG_TYPE_CLOSE[] = ")]>";

static bool sig_ends_with_operator(const char *qn, size_t end) {
    if (end < SIG_OPERATOR_LEN ||
        memcmp(qn + end - SIG_OPERATOR_LEN, "operator", SIG_OPERATOR_LEN) != 0) {
        return false;
    }
    size_t at = end - SIG_OPERATOR_LEN;
    return at == 0 || !sig_ident_char((unsigned char)qn[at - SIG_CHAR_LEN]);
}

/* Whether qn[0..end) ends in a leaf a suffix may follow: an identifier (but
 * not a make `$(VAR)` reference), the '>' closing template parameters, a C++
 * `operator...` leaf, or operator symbols — alone (Swift/Scala `+`, `==`) or
 * after a Scala `_` (`unary_!`). A path such as `app/(auth)`, an anonymous
 * `(anon)` leaf or an empty leaf is never a callable followed by a suffix. */
static bool sig_callable_leaf_before(const char *qn, size_t end) {
    size_t start = end;
    while (start > 0 && qn[start - SIG_CHAR_LEN] != '.') {
        start--;
    }
    if (start == end) {
        return false;
    }
    unsigned char last = (unsigned char)qn[end - SIG_CHAR_LEN];
    if (last == '>' || (sig_ident_char(last) && last != '$')) {
        return true;
    }
    if (end - start >= SIG_OPERATOR_LEN && memcmp(qn + start, "operator", SIG_OPERATOR_LEN) == 0) {
        return true;
    }
    size_t op = end;
    while (op > start && strchr(SIG_OPERATOR_CHARS, qn[op - SIG_CHAR_LEN]) != NULL) {
        op--;
    }
    return op < end && (op == start || qn[op - SIG_CHAR_LEN] == '_');
}

size_t cbm_qn_callable_base_len_named(const char *qn, const char *name) {
    size_t base = cbm_qn_callable_base_len(qn);
    if (!qn || !name) {
        return base;
    }
    size_t len = strlen(qn);
    size_t n = strlen(name);
    if (base == len || n == 0 || base < n || memcmp(qn + base - n, name, n) != 0) {
        return len;
    }
    size_t at = base - n;
    bool anchored = at == 0 || qn[at - SIG_CHAR_LEN] == '.' ||
                    (at >= SIG_SCOPE_SEP_LEN &&
                     memcmp(qn + at - SIG_SCOPE_SEP_LEN, "::", SIG_SCOPE_SEP_LEN) == 0);
    return anchored ? base : len;
}

/* Locate only a declaration's return marker, never a nested closure arrow or
 * an arrow in generic requirements. Shared by inverse and Swift registry. */
static bool sig_return_type_valid(const char *type) {
    char stack[SIG_DEPTH_LIMIT];
    unsigned depth = 0;
    if (!type[0] || strpbrk(type, ".#;{}") || strstr(type, "::") || strstr(type, "->")) {
        return false;
    }
    for (size_t i = 0; type[i]; i++) {
        char ch = type[i];
        if (ch == '>' && i > 0 && type[i - SIG_CHAR_LEN] == '=') {
            continue;
        }
        const char *closing = strchr(SIG_TYPE_CLOSE, ch);
        if (strchr(SIG_TYPE_OPEN, ch)) {
            if (depth == SIG_DEPTH_LIMIT) {
                return false;
            }
            stack[depth++] = ch;
        } else if (closing) {
            if (!depth) {
                return false;
            }
            depth--;
            if (stack[depth] != SIG_TYPE_OPEN[closing - SIG_TYPE_CLOSE]) {
                return false;
            }
        }
    }
    return depth == 0;
}

static size_t sig_swift_qualifiers_start(const char *text, size_t end) {
    static const char *const qualifiers[] = {"async", "static", "class"};
    for (size_t i = 0; i < sizeof(qualifiers) / sizeof(qualifiers[0]); i++) {
        size_t len = strlen(qualifiers[i]);
        if (end > len && memcmp(text + end - len, qualifiers[i], len) == 0 &&
            (text[end - len - SIG_CHAR_LEN] == ')' || text[end - len - SIG_CHAR_LEN] == ' ')) {
            end -= len;
            while (end && text[end - SIG_CHAR_LEN] == ' ') {
                end--;
            }
        }
    }
    return end;
}

size_t cbm_callable_return_offset(const char *suffix) {
    size_t len = strlen(suffix);
    if (!strstr(suffix, "=>")) {
        return len;
    }
    int parens = 0;
    int brackets = 0;
    int angles = 0;
    for (size_t i = 0; i + SIG_CHAR_LEN < len; i++) {
        char ch = suffix[i];
        bool arrow = ch == '=' && suffix[i + SIG_CHAR_LEN] == '>';
        size_t params_end = sig_swift_qualifiers_start(suffix, i);
        bool after_params = params_end && suffix[params_end - SIG_CHAR_LEN] == ')';
        if (arrow && after_params && parens == 0 && brackets == 0 && angles == 0) {
            return sig_return_type_valid(suffix + i + SIG_ARROW_LEN) ? i : 0;
        }
        if (ch == '(') {
            parens++;
        } else if (ch == ')') {
            parens--;
        } else if (ch == '[') {
            brackets++;
        } else if (ch == ']') {
            brackets--;
        } else if (ch == '<' &&
                   (angles > 0 || sig_ident_char((unsigned char)suffix[i + SIG_CHAR_LEN]))) {
            angles++;
        } else if (ch == '>' && angles > 0 && (i == 0 || suffix[i - SIG_CHAR_LEN] != '=')) {
            angles--;
        }
    }
    return len;
}

/* Optional "<tparams>" ending at the opening parameter parenthesis. */
static size_t sig_template_start(const char *qn, size_t params) {
    if (qn[params - SIG_CHAR_LEN] != '>') {
        return params;
    }
    int depth = 0;
    size_t start = params;
    while (start > 0) {
        start--;
        if (qn[start] == '>' && (start == 0 || qn[start - SIG_CHAR_LEN] != '=')) {
            depth++;
        } else if (qn[start] == '<') {
            depth--;
            if (depth == 0) {
                break;
            }
        } else if (qn[start] == '.') {
            return params;
        }
    }
    if (depth == 0 && start > 0 && qn[start - SIG_CHAR_LEN] != '.' &&
        !sig_ends_with_operator(qn, start)) {
        return start;
    }
    return params;
}

size_t cbm_qn_callable_base_len(const char *qn) {
    if (!qn) {
        return 0;
    }
    size_t len = strlen(qn);
    /* Trailing cvref (C++): const / volatile / & / && after the ')'. */
    size_t t = sig_swift_qualifiers_start(qn, cbm_callable_return_offset(qn));
    for (;;) {
        if (t > 0 && qn[t - SIG_CHAR_LEN] == '&') {
            t--;
        } else if (t >= SIG_CONST_LEN &&
                   memcmp(qn + t - SIG_CONST_LEN, "const", SIG_CONST_LEN) == 0) {
            t -= SIG_CONST_LEN;
        } else if (t >= SIG_VOLATILE_LEN &&
                   memcmp(qn + t - SIG_VOLATILE_LEN, "volatile", SIG_VOLATILE_LEN) == 0) {
            t -= SIG_VOLATILE_LEN;
        } else {
            break;
        }
    }
    if (t == 0 || qn[t - SIG_CHAR_LEN] != ')') {
        return len;
    }
    /* The balanced "(...)" that ends at t. */
    int depth = 0;
    size_t p = t;
    bool found = false;
    while (p > 0) {
        p--;
        if (qn[p] == ')') {
            depth++;
        } else if (qn[p] == '(') {
            depth--;
            if (depth == 0) {
                found = true;
                break;
            }
        }
    }
    if (!found || !sig_callable_leaf_before(qn, p)) {
        return len;
    }
    /* A bare C++ call-operator leaf `...operator()` is a name, not a suffix. */
    if (t - p == SIG_EMPTY_PARAMS_LEN && sig_ends_with_operator(qn, p)) {
        return len;
    }
    return sig_template_start(qn, p);
}
