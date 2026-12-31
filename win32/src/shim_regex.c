/*
 * shim_regex.c - 内蔵の POSIX 拡張正規表現 (zsh/regex の `=~` と pgrep が使う)
 *
 * Linux (glibc の regcomp / regexec) と同じ答えを返すことを目標にする。
 *   - 最も左の一致を選び、その中で最も長いものを選ぶ。
 *   - グループの範囲は、全体の範囲が決まった後に、書いた順の候補を優先して決める。
 *   - \b \B \< \> \w \W \s \S \` \' と後方参照 \1〜\9 が使える。角括弧の中の \ は普通の文字である。
 *   - 文字の範囲 [あ-ん] は、文字の番号の順とする。
 * glibc には無いが、以前から使えた次の書き方は残す: \d \D \n \r \t、[a-z-_] のような途中の「-」。
 *
 * 後方参照の無い式は、文字列の長さに比例する時間で調べ、再帰を使わない。
 * 式を命令の列に変える処理は shim_regex_compile.c、照合は shim_regex_match.c にある。
 */
#include "winzsh_internal.h"
#include "winzsh_regex.h"

static uint32_t decode_char(const char *s, size_t rem, size_t *step) {
    uint32_t c = 0;
    int n = wzsh_mbtowc(&c, s, rem);
    if (n > 0) {
        *step = (size_t)n;
        return c;
    }
    *step = 1;
    return RX_BAD_BYTE | (unsigned char)*s;
}

static size_t *identity_offsets(size_t len) {
    size_t *off = (size_t *)malloc((len + 1) * sizeof(*off));
    for (size_t i = 0; off && i <= len; i++) off[i] = i;
    return off;
}

int rx_decode(const char *s, size_t len, int bytes, uint32_t **chars, size_t **offsets, size_t *count) {
    uint32_t *out = (uint32_t *)malloc((len + 1) * sizeof(*out));
    size_t *off = NULL;
    size_t n = 0;
    *chars = NULL;
    *offsets = NULL;
    if (!out) return REG_ESPACE;
    for (size_t pos = 0; pos < len; n++) {
        unsigned char b = (unsigned char)s[pos];
        size_t step = 1;
        if (b >= 0x80 && !bytes && !off && !(off = identity_offsets(len))) {
            free(out);
            return REG_ESPACE;
        }
        out[n] = b < 0x80 || bytes ? b : decode_char(s + pos, len - pos, &step);
        if (off) off[n] = pos;
        pos += step;
    }
    out[n] = 0;
    if (off) off[n] = len;
    *chars = out;
    *offsets = off;
    *count = n;
    return 0;
}

int wzsh_regcomp(regex_t *preg, const char *regex, int cflags) {
    if (!preg || !regex) return REG_BADPAT;
    ZeroMemory(preg, sizeof(*preg));
    preg->cflags = cflags;
    rx_prog_t *prog = NULL;
    int err = rx_compile(regex, cflags, &prog);
    if (err) return err;
    preg->re_nsub = prog->groups;
    preg->internal = prog;
    return 0;
}

/* 文字の位置をバイトの位置に直して渡す */
static void export_spans(const regmatch_t *spans, size_t have, const size_t *off,
                         regmatch_t *pmatch, size_t nmatch) {
    for (size_t i = 0; i < nmatch; i++) {
        if (i >= have || spans[i].rm_so < 0 || spans[i].rm_eo < 0) {
            pmatch[i].rm_so = pmatch[i].rm_eo = -1;
        } else {
            pmatch[i].rm_so = off ? (regoff_t)off[spans[i].rm_so] : spans[i].rm_so;
            pmatch[i].rm_eo = off ? (regoff_t)off[spans[i].rm_eo] : spans[i].rm_eo;
        }
    }
}

int wzsh_regexec(const regex_t *preg, const char *string, size_t nmatch, regmatch_t pmatch[], int eflags) {
    if (!preg || !preg->internal || !string) return REG_NOMATCH;
    const rx_prog_t *prog = (const rx_prog_t *)preg->internal;
    int want = nmatch > 0 && pmatch && !(preg->cflags & REG_NOSUB);
    regmatch_t *spans = NULL;
    uint32_t *text;
    size_t *off;
    size_t len;
    int err = rx_decode(string, strlen(string), prog->bytes, &text, &off, &len);
    if (err) return err;
    if (want && !(spans = (regmatch_t *)malloc((prog->groups + 1) * sizeof(*spans)))) {
        err = REG_ESPACE;
    } else {
        err = rx_match(prog, text, len, eflags, spans);
        if (!err && want) export_spans(spans, prog->groups + 1, off, pmatch, nmatch);
    }
    free(spans);
    free(off);
    free(text);
    return err;
}

/* 文言は glibc に合わせる */
static const char *error_message(int errcode) {
    switch (errcode) {
    case 0:            return "Success";
    case REG_NOMATCH:  return "No match";
    case REG_BADPAT:   return "Invalid regular expression";
    case REG_ECOLLATE: return "Invalid collation character";
    case REG_ECTYPE:   return "Invalid character class name";
    case REG_EESCAPE:  return "Trailing backslash";
    case REG_ESUBREG:  return "Invalid back reference";
    case REG_EBRACK:   return "Unmatched [, [^, [:, [., or [=";
    case REG_EPAREN:   return "Unmatched ( or \\(";
    case REG_EBRACE:   return "Unmatched \\{";
    case REG_BADBR:    return "Invalid content of \\{\\}";
    case REG_ERANGE:   return "Invalid range end";
    case REG_ESPACE:   return "Memory exhausted";
    case REG_BADRPT:   return "Invalid preceding regular expression";
    case REG_ESIZE:    return "Regular expression too big";
    default:           return "Unknown regular expression error";
    }
}

size_t wzsh_regerror(int errcode, const regex_t *preg, char *errbuf, size_t errbuf_size) {
    (void)preg;
    const char *msg = error_message(errcode);
    if (errbuf && errbuf_size > 0) {
        strncpy(errbuf, msg, errbuf_size - 1);
        errbuf[errbuf_size - 1] = '\0';
    }
    return strlen(msg) + 1;
}

void wzsh_regfree(regex_t *preg) {
    if (preg && preg->internal) {
        rx_free((rx_prog_t *)preg->internal);
        preg->internal = NULL;
    }
}
