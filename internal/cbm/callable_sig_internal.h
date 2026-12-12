#ifndef CBM_CALLABLE_SIG_INTERNAL_H
#define CBM_CALLABLE_SIG_INTERNAL_H

#include <ctype.h>
#include <stdbool.h>

enum { SIG_DEPTH_LIMIT = 64, SIG_CHAR_LEN = 1 };

static inline bool sig_ident_char(unsigned char ch) {
    return isalnum(ch) || ch == '_' || ch == '$' || ch >= 0x80;
}

#endif
