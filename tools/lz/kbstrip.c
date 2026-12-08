/* kbstrip IN OUT NAME...: copies the text of IN to OUT and, for every NAME, turns the definition
 *     static <type> NAME[<n>] = { ... };
 * into the declaration
 *     static <type> NAME[<n>];
 * (the initializer removed; the element type and the length stay). Used at build time (SZ4, cmake/EmberCompress.cmake) on
 * third_party/kb/kb_text_shape.h: the Unicode tables of kb_text_shape then are zero-initialized statics that the library
 * fills from LZ-compressed streams (src/text/kb_impl.c). Fails, and writes no OUT, if a NAME is not defined exactly once
 * in that shape or if its declaration is const (the table must be writable). OUT is written only when its content
 * differs from what is there, so an unchanged header does not rebuild what includes it. Prints the bytes removed. */
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    size_t start; /* first byte of the initializer: the space before "=" */
    size_t end;   /* one past the closing "}" */
} cut;

static char *read_all(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return nullptr;
    }
    char *s = nullptr;
    long sz = -1;
    if (fseek(f, 0, SEEK_END) == 0) {
        sz = ftell(f);
    }
    if (sz >= 0 && fseek(f, 0, SEEK_SET) == 0) {
        s = malloc((size_t)sz + 1);
    }
    if (!s || fread(s, 1, (size_t)sz, f) != (size_t)sz) {
        free(s);
        fclose(f);
        return nullptr;
    }
    fclose(f);
    s[sz] = 0;
    *size = (size_t)sz;
    return s;
}

static bool word_char(char c)
{
    return isalnum((unsigned char)c) || c == '_';
}

/* The end of the initializer whose "{" is at s[open]: one past its matching "}", then the ";" must follow (blanks and
 * comments between are skipped). Returns 0 when malformed. */
static size_t initializer_end(const char *s, size_t open, size_t *semi)
{
    int depth = 0;
    size_t i = open;
    for (; s[i]; i++) {
        if (s[i] == '/' && s[i + 1] == '*') {
            const char *e = strstr(s + i + 2, "*/");
            if (!e) {
                return 0;
            }
            i = (size_t)(e - s) + 1;
        } else if (s[i] == '/' && s[i + 1] == '/') {
            while (s[i] && s[i] != '\n') {
                i++;
            }
            if (!s[i]) {
                return 0;
            }
        } else if (s[i] == '{') {
            depth++;
        } else if (s[i] == '}') {
            if (--depth == 0) {
                break;
            }
        }
    }
    if (s[i] != '}') {
        return 0;
    }
    size_t end = i + 1;
    size_t j = end;
    while (isspace((unsigned char)s[j])) {
        j++;
    }
    if (s[j] != ';') {
        return 0;
    }
    *semi = j;
    return end;
}

/* Finds the one definition of name. 0: ok; 1: not defined exactly once in the shape; 2: const. */
static int find_def(const char *s, const char *name, cut *out, size_t *semi)
{
    size_t nl = strlen(name);
    int found = 0;
    for (const char *p = s; (p = strstr(p, name)) != nullptr; p += nl) {
        bool word_start = p == s || !word_char(p[-1]);
        const char *q = p + nl;
        if (!word_start || *q != '[') {
            continue;
        }
        q++;
        if (!isdigit((unsigned char)*q)) {
            continue;
        }
        while (isalnum((unsigned char)*q)) {
            q++;
        }
        if (*q != ']') {
            continue;
        }
        const char *r = q + 1; /* after "]" */
        while (*r == ' ' || *r == '\t') {
            r++;
        }
        if (*r != '=') {
            continue;
        }
        r++;
        while (isspace((unsigned char)*r)) {
            r++;
        }
        if (*r != '{') {
            continue;
        }
        size_t semi_at = 0;
        size_t end = initializer_end(s, (size_t)(r - s), &semi_at);
        if (end == 0) {
            return 1;
        }
        /* The declaration text before the name, back to the start of its line. */
        const char *ls = p;
        while (ls > s && ls[-1] != '\n') {
            ls--;
        }
        for (const char *w = ls; w + 5 <= p; w++) {
            if (strncmp(w, "const", 5) == 0 && (w == ls || !word_char(w[-1])) && !word_char(w[5])) {
                return 2;
            }
        }
        if (++found > 1) {
            return 1;
        }
        out->start = (size_t)(q + 1 - s);
        out->end = end;
        *semi = semi_at;
    }
    return found == 1 ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: kbstrip IN OUT NAME...\n");
        return 2;
    }
    size_t n = 0;
    char *s = read_all(argv[1], &n);
    if (!s) {
        fprintf(stderr, "kbstrip: cannot read %s\n", argv[1]);
        return 1;
    }
    int names = argc - 3;
    cut *cuts = calloc((size_t)names, sizeof *cuts);
    size_t *semis = calloc((size_t)names, sizeof *semis);
    if (!cuts || !semis) {
        fprintf(stderr, "kbstrip: out of memory\n");
        return 1;
    }
    for (int i = 0; i < names; i++) {
        int r = find_def(s, argv[3 + i], &cuts[i], &semis[i]);
        if (r == 2) {
            fprintf(stderr, "kbstrip: %s is const in %s\n", argv[3 + i], argv[1]);
            return 1;
        }
        if (r != 0) {
            fprintf(stderr, "kbstrip: %s is not defined exactly once as \"NAME[n] = { ... };\" in %s\n", argv[3 + i],
                    argv[1]);
            return 1;
        }
    }
    /* Apply the cuts in text order. Each is [start, semi): the text from after "]" up to the ";" is dropped. */
    char *o = malloc(n + 1);
    if (!o) {
        fprintf(stderr, "kbstrip: out of memory\n");
        return 1;
    }
    size_t on = 0, at = 0, removed = 0;
    for (int done = 0; done < names; done++) {
        int best = -1;
        for (int i = 0; i < names; i++) {
            if (cuts[i].start >= at && (best < 0 || cuts[i].start < cuts[best].start)) {
                best = i;
            }
        }
        if (best < 0 || cuts[best].end > semis[best]) {
            fprintf(stderr, "kbstrip: overlapping definitions in %s\n", argv[1]);
            return 1;
        }
        memcpy(o + on, s + at, cuts[best].start - at);
        on += cuts[best].start - at;
        removed += semis[best] - cuts[best].start;
        at = semis[best];
        cuts[best].start = (size_t)-1; /* used */
        for (int i = 0; i < names; i++) {
            if (i != best && cuts[i].start < at) {
                fprintf(stderr, "kbstrip: overlapping definitions in %s\n", argv[1]);
                return 1;
            }
        }
    }
    memcpy(o + on, s + at, n - at);
    on += n - at;

    size_t old_n = 0;
    char *old = read_all(argv[2], &old_n);
    bool same = old != nullptr && old_n == on && memcmp(old, o, on) == 0;
    if (!same) {
        FILE *f = fopen(argv[2], "wb");
        if (!f || fwrite(o, 1, on, f) != on || fclose(f) != 0) {
            fprintf(stderr, "kbstrip: cannot write %s\n", argv[2]);
            return 1;
        }
    }
    printf("%zu\n", removed);
    return 0;
}
