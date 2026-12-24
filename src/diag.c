#include "diag.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// --- the documents -----------------------------------------------------------

// Chained rather than counted: no cap to run into.
typedef struct Doc Doc;
struct Doc {
    Doc        *prev;
    const char *path;
    Str         live, pristine;
};

static Doc    *last_doc;
static Arena  *arena; // for what is built here; any document's arena will do

void diag_document(Arena *a, const char *path, Str live, Str pristine)
{
    assert(live.n == pristine.n);
    Doc *d = New(a, Doc, 1);
    *d       = (Doc){last_doc, path, live, pristine};
    last_doc = d;
    arena    = a;
}

// --- tokens ------------------------------------------------------------------

static bool starts_value(char c)
{
    return c == '"' || c == '-' || (c >= '0' && c <= '9') ||
           c == 't' || c == 'f' || c == 'n' || c == '[' || c == '{';
}

// How far the token at `i` runs. A container is measured only to its line's
// end: a caret under three megabytes of minified schema helps nobody, and one
// line is the most that ever gets quoted.
static ptrdiff_t token_len(Str t, ptrdiff_t i)
{
    char c = t.p[i];
    if (c == '"') {
        ptrdiff_t j = i + 1;
        while (j < t.n && t.p[j] != '"') {
            if (t.p[j] == '\\') j++; // whatever follows, it closes nothing
            j++;
        }
        return (j < t.n ? j + 1 : t.n) - i; // unterminated ends the text
    }
    if (c == '[' || c == '{') {
        // Brackets nest, so counting one kind reaches the right close.
        char    close = c == '[' ? ']' : '}';
        int32_t depth = 0;
        for (ptrdiff_t j = i; j < t.n && t.p[j] != '\n'; j++) {
            if (t.p[j] == '"')        j += token_len(t, j) - 1;
            else if (t.p[j] == c)     depth++;
            else if (t.p[j] == close && --depth == 0) return j + 1 - i;
        }
        return 1;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        ptrdiff_t j = i;
        while (j < t.n && (t.p[j] == '-' || t.p[j] == '+' || t.p[j] == '.' ||
                           t.p[j] == 'e' || t.p[j] == 'E' ||
                           (t.p[j] >= '0' && t.p[j] <= '9'))) j++;
        return j - i;
    }
    if (c == 't' || c == 'f' || c == 'n') {
        ptrdiff_t j = i;
        while (j < t.n && t.p[j] >= 'a' && t.p[j] <= 'z') j++;
        return j - i;
    }
    return 1; // a structural character stands alone
}

// --- the walk ----------------------------------------------------------------

enum { DEPTH_MAX = 512 }; // the decoder's own limit, so nothing reaches deeper

typedef struct {
    Str     key;    // the member name, when the container is an object
    int32_t index;  // the element number, when it is an array
    bool    object;
} Frame;

typedef struct {
    Frame     stack[DEPTH_MAX];
    int32_t   depth;
    ptrdiff_t tok, tok_n; // the offending token, -1 if the text offered none
    bool      value_slot;
} Walk;

// Reads `text` as far as `stop`, keeping the containers it is inside.
// Anything it cannot read ends the walk: a decode that failed on malformed
// input stopped in the same place, and guessing past it would invent a path.
static Walk walk_to(Str text, ptrdiff_t stop)
{
    Walk      w    = {.tok = -1};
    ptrdiff_t i    = 0, last = -1, last_n = 0;
    bool      want = true; // a value comes first, at the top level

    while (true) {
        while (i < text.n && (unsigned char)text.p[i] <= ' ') i++;
        if (i >= stop || i >= text.n) break;

        char c = text.p[i];
        if (c == '{' || c == '[') {
            assert(w.depth < DEPTH_MAX);
            w.stack[w.depth++] = (Frame){.object = c == '{'};
            want = c == '[';
            i++;
        } else if (c == '}' || c == ']') {
            if (w.depth == 0) break;
            w.depth--;
            want = false;
            i++;
        } else if (c == ',') {
            if (w.depth == 0) break;
            Frame *f = &w.stack[w.depth - 1];
            if (f->object) f->key = (Str){0}; // that member is behind us now
            else           f->index++;
            want = !f->object;
            i++;
        } else if (c == ':') {
            want = true;
            i++;
        } else {
            ptrdiff_t n = token_len(text, i);
            // A string where a key belongs names the member it opens; anything
            // else is a value, and is what the caret falls back to.
            if (c == '"' && !want && w.depth && w.stack[w.depth - 1].object)
                w.stack[w.depth - 1].key = (Str){text.p + i + 1, n - 2};
            else
                last = i, last_n = n;
            if (i + n > stop) { w.tok = i, w.tok_n = n; break; }
            want = false;
            i += n;
        }
    }
    w.value_slot = want;

    // A number is reported once it has been read, so an offset that lands on
    // the bracket closing it is still about the number. A bracket with
    // something else in front of it -- a comma, most often -- is itself the
    // news, and so is a value the walk stopped at the start of. Anything else
    // is punctuation, and the value before it is what to point at.
    if (w.tok < 0) {
        bool after = last >= 0 && last + last_n == stop;
        bool bound = i < text.n && (text.p[i] == '}' || text.p[i] == ']');
        if (i < text.n && (starts_value(text.p[i]) || (bound && !after)))
            w.tok = i, w.tok_n = token_len(text, i);
        else
            w.tok = last, w.tok_n = last_n;
    }
    return w;
}

static Str pointer_of(const Walk *w)
{
    Sb b = sb_new(arena);
    sb_ch(&b, '#');
    for (int32_t i = 0; i < w->depth; i++) {
        Str k = w->stack[i].key;
        if (w->stack[i].object && k.n == 0) break; // the key is not read yet
        sb_ch(&b, '/');
        if (!w->stack[i].object) { sb_i64(&b, w->stack[i].index); continue; }
        for (ptrdiff_t j = 0; j < k.n; j++) // RFC 6901, so a key reads back
            if (k.p[j] == '~')      sb_cstr(&b, "~0");
            else if (k.p[j] == '/') sb_cstr(&b, "~1");
            else                    sb_ch(&b, k.p[j]);
    }
    return sb_done(&b, arena);
}

// The members a message should name, innermost first. An array index is not
// one, so a failure under allOf[2] answers to allOf.
static void keys_of(const Walk *w, Str *key, Str *parent)
{
    for (int32_t i = w->depth - 1; i >= 0; i--) {
        if (!w->stack[i].object || !w->stack[i].key.n) continue;
        if (!key->n) { *key = w->stack[i].key; continue; }
        *parent = w->stack[i].key;
        return;
    }
}

Where diag_at(const char *at)
{
    const Doc *d = last_doc;
    while (d && !(at >= d->live.p && at <= d->live.p + d->live.n)) d = d->prev;
    // A pointer no document backs: null, for a type the generator named itself
    // instead of reading the name out of a document -- a root schema takes its
    // name from its $id. There is nothing to place, so the message stands
    // alone, and diag_warn's unpositioned warning arrives the same way.
    if (!d) return (Where){0};

    Str       t   = d->pristine;
    Walk      w   = walk_to(t, at - d->live.p);
    ptrdiff_t tok = w.tok >= 0 ? w.tok : at - d->live.p;

    // The caret's line is the token's, not the offset's: a string can begin
    // several lines earlier than the byte complained about.
    ptrdiff_t bol = tok, eol = tok;
    while (bol > 0 && t.p[bol - 1] != '\n') bol--;
    while (eol < t.n && t.p[eol] != '\n') eol++;
    if (eol > bol && t.p[eol - 1] == '\r') eol--;

    int32_t line = 1;
    for (ptrdiff_t i = 0; i < bol; i++) line += t.p[i] == '\n';

    ptrdiff_t back = tok;
    while (back > 0 && (unsigned char)t.p[back - 1] <= ' ') back--;

    Where here = {
        .file       = str_from(d->path),
        .line       = line,
        .line_text  = (Str){t.p + bol, eol - bol},
        .span       = tok - bol,
        .span_n     = tok + w.tok_n > eol ? eol - tok : w.tok_n,
        .token      = (Str){t.p + tok, w.tok_n},
        .pointer    = pointer_of(&w),
        .found      = tok < t.n ? t.p[tok] : 0,
        .before     = back > 0 ? t.p[back - 1] : 0,
        .is_value   = tok < t.n && w.tok_n && starts_value(t.p[tok]),
        .value_slot = w.value_slot,
    };
    keys_of(&w, &here.key, &here.parent);
    return here;
}

// --- reporting ---------------------------------------------------------------

Sb diag_msg(void)
{
    assert(arena); // no document read yet, so nothing can have failed in one
    return sb_new(arena);
}

Str diag_text(Sb *b)
{
    return sb_done(b, arena);
}

enum { QUOTE = 78 }; // columns of the source line; a minified one is thousands

// `kind` is what stands in front of the message: nothing for an error, so the
// common case reads as the compiler's own, and "warning: " for the report the
// run survives.
static void report(Where w, Str m, Str note, const char *kind)
{
    if (w.file.n == 0) { // an arena pointer: nowhere to place, so say it plain
        fprintf(stderr, "schemac: %s%.*s\n", kind, (int)m.n, m.p);
        return;
    }

    fprintf(stderr, "schemac: %.*s:%d:%td: %s%.*s\n", (int)w.file.n, w.file.p,
            w.line, w.span + 1, kind, (int)m.n, m.p);

    // A window around the caret, since one line of a minified schema is the
    // whole document.
    Str       line = w.line_text;
    ptrdiff_t from = 0;
    if (line.n > QUOTE && w.span > QUOTE / 2) from = w.span - QUOTE / 2;
    ptrdiff_t to = from + QUOTE < line.n ? from + QUOTE : line.n;

    fputs("    ", stderr);
    if (from) fputs("...", stderr);
    fwrite(line.p + from, 1, (size_t)(to - from), stderr);
    if (to < line.n) fputs("...", stderr);
    fputc('\n', stderr);

    // Tabs are copied through rather than counted, so the caret lands under
    // the token whatever the reader's tab stops are.
    fputs("    ", stderr);
    if (from) fputs("   ", stderr);
    for (ptrdiff_t i = from; i < w.span; i++)
        fputc(line.p[i] == '\t' ? '\t' : ' ', stderr);
    ptrdiff_t carets = w.span_n ? w.span_n : 1;
    if (w.span + carets > to) carets = to - w.span;
    if (carets < 1) carets = 1;
    for (ptrdiff_t i = 0; i < carets; i++) fputc('^', stderr);
    fputc('\n', stderr);

    if (w.pointer.n > 1)
        fprintf(stderr, "  in %.*s\n", (int)w.pointer.n, w.pointer.p);
    if (note.n)
        fprintf(stderr, "  note: %.*s\n", (int)note.n, note.p);
}

void diag_warn(Where w, Sb *msg, Str note)
{
    report(w, diag_text(msg), note, "warning: ");
}

[[noreturn]] void diag_die(Where w, Sb *msg, Str note)
{
    report(w, diag_text(msg), note, "");
    exit(1);
}

// --- suggestions -------------------------------------------------------------

// Levenshtein over two rows. Names this long are not typos of one another, so
// the limit doubles as the bound on the row.
static int32_t edit_distance(Str a, Str b)
{
    enum { LIMIT = 64 };
    if (a.n > LIMIT || b.n > LIMIT) return INT32_MAX;

    int32_t row[LIMIT + 1];
    for (ptrdiff_t j = 0; j <= b.n; j++) row[j] = (int32_t)j;

    for (ptrdiff_t i = 1; i <= a.n; i++) {
        int32_t diag = row[0];
        row[0] = (int32_t)i;
        for (ptrdiff_t j = 1; j <= b.n; j++) {
            int32_t was = row[j];
            int32_t sub = diag + (a.p[i - 1] != b.p[j - 1]);
            int32_t del = row[j] + 1, ins = row[j - 1] + 1;
            int32_t min = sub < del ? sub : del;
            row[j] = min < ins ? min : ins;
            diag   = was;
        }
    }
    return row[b.n];
}

Str diag_nearest(Str want, const Str *names, int32_t n)
{
    Str     best   = {0};
    int32_t best_d = INT32_MAX;
    for (int32_t i = 0; i < n; i++) {
        int32_t d = edit_distance(want, names[i]);
        if (d >= best_d) continue;
        best   = names[i];
        best_d = d;
    }
    // Within a third of the longer name: "Tool" for "Tools" is a slip, "Tool"
    // for "Widget" is a different word and saying so would be noise.
    ptrdiff_t len = want.n > best.n ? want.n : best.n;
    return best_d != INT32_MAX && best_d * 3 <= len ? best : (Str){0};
}
