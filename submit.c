/*
 * submit.c -- a JCL-like batch subsystem for Linux
 *
 * Reads a "deck" file and compiles it into a bash script, then runs it.
 * Iteration 1: //JOB //TMP //EXE //DEF //REM //END.  (IF/FOR/blocks,
 * //SET symbols and //PROC are planned for iteration 2.)
 *
 * Build:   cc -Wall -Wextra -O2 -o submit submit.c
 *
 * Usage:   submit [-n] [-c] [-o script] deckfile
 *            -n   print the generated script on stdout, do not run it
 *            -c   check the deck only (parse and validate), do not run
 *            -o f write the generated script to file f, do not run it
 *
 * Exit status: the job's return code; 2 if the deck has errors;
 *              1 for usage or system errors.
 *
 * Deck grammar (command names and keys are case-insensitive):
 *
 *   //JOB jobname [user=u] [class=A|B] [print=queue] [disp=print|mail]
 *         [banner=yes|no]
 *   //REM any comment text
 *   //TMP name [scope=job|step] [action=overwrite|append] [delim=XX]
 *   ...data lines...
 *   (a line holding exactly two slashes and an asterisk ends the data)
 *   //EXE stepname "command line" [onerror=continue]
 *   //DEF handle=N (file=path | tempfile=name | inline)
 *         [mode=read|write|append] [disp=print|mail|keep|delete[,...]]
 *         [delim=XX]
 *   //END
 *
 * DEFs belong to the //EXE above them.  Only //EXE and //END close a step.
 * disp=print on a DEF delivers the file to the job's destination: the
 * printer, or (with //JOB disp=mail) the job's single mail message.
 * disp=mail (or email) on a DEF always mails that file to the job's user.
 *
 * Configuration (key=value lines, '#' comments), read from /etc/submit.rc
 * and then ~/.submitrc:
 *   default_printer=queue    load_limit=4.0    load_poll=30
 *   tmpdir=/tmp              umask=077
 *   print_command=...        how a file is printed; %f = the file, %q = the
 *                            print queue, %% = a percent sign.  Default is lpr
 *                            (or lp).  Example, landscape and two-sided:
 *                            print_command=enscript -q -r -p - %f | lpr -P %q -o sides=two-sided-short-edge
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define VERSION    "0.1"
#define SYSTEM_RC  "/etc/submit.rc"
#define MAXPARAMS  16
#define MAXHANDLE  99

/* ------------------------------------------------------------------ */
/* Data structures                                                     */
/* ------------------------------------------------------------------ */

enum { SCOPE_JOB, SCOPE_STEP };
enum { MODE_READ, MODE_WRITE, MODE_APPEND };
enum { DISP_PRINT = 1, DISP_KEEP = 2, DISP_DELETE = 4, DISP_MAIL = 8 };

typedef struct {
    char  *name;
    char **lines;
    int    nlines;
    int    scope;
    int    append;
    int    line;          /* deck line of the //TMP statement        */
    int    step;          /* step index a scope=step TMP binds to    */
} Tmp;

typedef struct {
    int    handle;
    char  *file;          /* file=                                   */
    char  *tempfile;      /* tempfile=                               */
    int    inl;           /* inline data                             */
    char **lines;
    int    nlines;
    char  *inname;        /* generated file name holding inline data */
    int    mode;
    int    disp;
    int    line;
} Def;

typedef struct {
    char  *name;
    char  *cmd;
    int    cont;          /* onerror=continue                        */
    int    line;
    Def   *defs;
    int    ndefs, capdefs;
} Step;

typedef struct {
    char  *name, *user, *print;
    int    cls;           /* 'A' or 'B'                              */
    int    disp;          /* where the job log goes: PRINT or MAIL   */
    int    banner;        /* put a banner page first (default yes)   */
    int    line;
    uid_t  uid;
    gid_t  gid;
    int    haveuid;
} Job;

typedef struct {
    char  *key;
    char  *val;           /* NULL for a bare word such as "inline"   */
} Param;

typedef struct {
    char  *printer;
    double load_limit;
    int    load_poll;
    char  *tmpdir;
    char  *umask;
    char  *print_cmd;
} Config;

/* ------------------------------------------------------------------ */
/* Globals                                                             */
/* ------------------------------------------------------------------ */

static Config cfg = { NULL, 4.0, 30, NULL, NULL, NULL };
static Job    job;
static Tmp   *tmps;   static int ntmps,  captmps;
static Step  *steps;  static int nsteps, capsteps;

static const char *deckname = "deck";
static FILE   *dfp;
static char   *lbuf;
static size_t  lcap;
static int     lineno;
static int     nerrors, nwarnings;
static int     marker_counter;

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) { fputs("submit: out of memory\n", stderr); exit(1); }
    return p;
}

static void *xrealloc(void *old, size_t n)
{
    void *p = realloc(old, n ? n : 1);
    if (!p) { fputs("submit: out of memory\n", stderr); exit(1); }
    return p;
}

static char *xstrdup(const char *s)
{
    char *p = xmalloc(strlen(s) + 1);
    strcpy(p, s);
    return p;
}

static void err_at(int line, const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "%s:%d: error: ", deckname, line);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    nerrors++;
}

static void warn_at(int line, const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "%s:%d: warning: ", deckname, line);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    nwarnings++;
}

static void strip_eol(char *s)
{
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = 0;
}

static void rtrim(char *s)
{
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = 0;
}

static int is_blank(const char *s)
{
    for (; *s; s++) if (!isspace((unsigned char)*s)) return 0;
    return 1;
}

static int is_abs(const char *p)
{
    return p[0] == '/' || p[0] == '~';
}

/* Next whitespace-delimited word; terminates it in place. */
static char *next_word(char **pp)
{
    char *p = *pp, *w;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!*p) { *pp = p; return NULL; }
    w = p;
    while (*p && !isspace((unsigned char)*p)) p++;
    if (*p) *p++ = 0;
    *pp = p;
    return w;
}

/* Split "key=value key2=\"a b\" bare" into params, in place.
 * Returns the count, or -1 on a malformed string. */
static int split_params(char *s, Param *p, int max)
{
    int n = 0;
    for (;;) {
        char *tok;
        while (*s && isspace((unsigned char)*s)) s++;
        if (!*s) break;
        if (n >= max) return -1;
        tok = s;
        while (*s && !isspace((unsigned char)*s) && *s != '=') s++;
        p[n].key = tok;
        if (*s == '=') {
            *s++ = 0;
            if (*s == '"') {
                s++;
                p[n].val = s;
                while (*s && *s != '"') s++;
                if (!*s) return -1;
                *s++ = 0;
            } else {
                p[n].val = s;
                while (*s && !isspace((unsigned char)*s)) s++;
                if (*s) *s++ = 0;
            }
        } else {
            if (*s) *s++ = 0;
            p[n].val = NULL;
        }
        n++;
    }
    return n;
}

static const char *getp(const Param *p, int n, const char *key)
{
    int i;
    for (i = 0; i < n; i++)
        if (strcasecmp(p[i].key, key) == 0) return p[i].val ? p[i].val : "";
    return NULL;
}

static void check_keys(const Param *p, int n, const char **allowed,
                       int line, const char *stmt)
{
    int i, j;
    for (i = 0; i < n; i++) {
        int ok = 0;
        for (j = 0; allowed[j]; j++)
            if (strcasecmp(p[i].key, allowed[j]) == 0) { ok = 1; break; }
        if (!ok) err_at(line, "unknown parameter '%s' on //%s", p[i].key, stmt);
    }
}

static int valid_name(const char *s, const char *extra_ok, int max)
{
    size_t i, n = strlen(s);
    if (n == 0 || (int)n > max) return 0;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!(isalnum(c) || c == '_' || strchr(extra_ok, c))) return 0;
    }
    return 1;
}

/* A TMP name must be a plain file name inside the job directory. */
static int valid_tmpname(const char *s)
{
    if (!valid_name(s, ".-", 100)) return 0;
    if (!(isalnum((unsigned char)s[0]) || s[0] == '_')) return 0;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Configuration                                                       */
/* ------------------------------------------------------------------ */

static void load_config(const char *path)
{
    FILE *f = fopen(path, "r");
    char *line = NULL;
    size_t cap = 0;
    if (!f) return;
    while (getline(&line, &cap, f) != -1) {
        char *k, *v;
        strip_eol(line);
        k = line;
        while (isspace((unsigned char)*k)) k++;
        if (*k == '#' || *k == 0) continue;
        v = strchr(k, '=');
        if (!v) continue;
        *v++ = 0;
        rtrim(k);
        while (isspace((unsigned char)*v)) v++;
        rtrim(v);
        if (!strcmp(k, "default_printer"))      cfg.printer = xstrdup(v);
        else if (!strcmp(k, "load_limit"))      cfg.load_limit = atof(v);
        else if (!strcmp(k, "load_poll")) {
            int n = atoi(v);
            if (n > 0) cfg.load_poll = n;
        }
        else if (!strcmp(k, "print_command") && *v) cfg.print_cmd = xstrdup(v);
        else if (!strcmp(k, "tmpdir") && v[0] == '/') cfg.tmpdir = xstrdup(v);
        else if (!strcmp(k, "umask") && strspn(v, "01234567") == strlen(v)
                 && strlen(v) > 0 && strlen(v) <= 4)
            cfg.umask = xstrdup(v);
    }
    free(line);
    fclose(f);
}

/* ------------------------------------------------------------------ */
/* Deck parsing                                                        */
/* ------------------------------------------------------------------ */

static void add_line(char ***lines, int *n, int *cap, char *s)
{
    if (*n >= *cap) {
        *cap = *cap ? *cap * 2 : 16;
        *lines = xrealloc(*lines, (size_t)*cap * sizeof **lines);
    }
    (*lines)[(*n)++] = s;
}

/* Read data lines up to a line that is exactly 'delim' (trailing blanks
 * ignored).  Everything else, including //END and //EXE, is data. */
static void read_data(const char *delim, char ***lines, int *n, int open_line)
{
    int cap = 0;
    ssize_t len;
    *lines = NULL;
    *n = 0;
    while ((len = getline(&lbuf, &lcap, dfp)) != -1) {
        char *t;
        int hit;
        lineno++;
        strip_eol(lbuf);
        t = xstrdup(lbuf);
        rtrim(t);
        hit = (strcmp(t, delim) == 0);
        free(t);
        if (hit) return;
        add_line(lines, n, &cap, xstrdup(lbuf));
    }
    err_at(open_line, "data starting here is not ended by '%s' before end of file",
           delim);
}

static Tmp *new_tmp(void)
{
    Tmp *t;
    if (ntmps == captmps) {
        captmps = captmps ? captmps * 2 : 8;
        tmps = xrealloc(tmps, (size_t)captmps * sizeof *tmps);
    }
    t = &tmps[ntmps++];
    memset(t, 0, sizeof *t);
    t->step = -1;
    return t;
}

static int new_step(void)
{
    Step *s;
    if (nsteps == capsteps) {
        capsteps = capsteps ? capsteps * 2 : 8;
        steps = xrealloc(steps, (size_t)capsteps * sizeof *steps);
    }
    s = &steps[nsteps];
    memset(s, 0, sizeof *s);
    return nsteps++;
}

static Def *new_def(Step *s)
{
    Def *d;
    if (s->ndefs == s->capdefs) {
        s->capdefs = s->capdefs ? s->capdefs * 2 : 4;
        s->defs = xrealloc(s->defs, (size_t)s->capdefs * sizeof *s->defs);
    }
    d = &s->defs[s->ndefs++];
    memset(d, 0, sizeof *d);
    return d;
}

static void parse_job(char *rest, int line)
{
    static const char *keys[] = { "user", "class", "print", "disp", "banner", NULL };
    Param p[MAXPARAMS];
    char *name = next_word(&rest);
    int n;
    const char *v;

    job.line = line;
    job.cls = 'A';
    job.disp = DISP_PRINT;
    job.banner = 1;
    if (!name) { err_at(line, "//JOB needs a job name"); return; }
    if (!valid_name(name, ".-", 64))
        err_at(line, "job name '%s' must be letters, digits, '_', '.', '-'", name);
    job.name = xstrdup(name);

    n = split_params(rest, p, MAXPARAMS);
    if (n < 0) { err_at(line, "malformed parameters on //JOB"); return; }
    check_keys(p, n, keys, line, "JOB");

    if ((v = getp(p, n, "user")) != NULL) {
        if (!*v) err_at(line, "user= needs a value");
        else job.user = xstrdup(v);
    }
    if ((v = getp(p, n, "print")) != NULL) {
        if (!*v) err_at(line, "print= needs a value");
        else job.print = xstrdup(v);
    }
    if ((v = getp(p, n, "disp")) != NULL) {
        if (strcasecmp(v, "print") == 0)
            job.disp = DISP_PRINT;
        else if (strcasecmp(v, "mail") == 0 || strcasecmp(v, "email") == 0)
            job.disp = DISP_MAIL;
        else err_at(line, "disp= on //JOB must be print or mail, not '%s'", v);
    }
    if ((v = getp(p, n, "banner")) != NULL) {
        if (strcasecmp(v, "yes") == 0 || strcasecmp(v, "on") == 0)
            job.banner = 1;
        else if (strcasecmp(v, "no") == 0 || strcasecmp(v, "off") == 0)
            job.banner = 0;
        else err_at(line, "banner= must be yes or no, not '%s'", v);
    }
    if ((v = getp(p, n, "class")) != NULL) {
        if (strcasecmp(v, "A") == 0)      job.cls = 'A';
        else if (strcasecmp(v, "B") == 0) job.cls = 'B';
        else err_at(line, "class= must be A or B, not '%s'", v);
    }
}

/* Step-scope TMPs waiting for the next //EXE to bind to. */
static int *pending;
static int  npending, cappending;

static void parse_tmp(char *rest, int line)
{
    static const char *keys[] = { "scope", "action", "delim", NULL };
    Param p[MAXPARAMS];
    char *name = next_word(&rest);
    const char *v, *delim = "//*";
    Tmp *t;
    int n, scope = SCOPE_JOB, append = 0, idx;

    n = name ? split_params(rest, p, MAXPARAMS) : 0;
    if (!name) err_at(line, "//TMP needs a file name");
    else if (!valid_tmpname(name))
        err_at(line, "TMP name '%s' must be a plain file name "
               "(letters, digits, '_', '.', '-')", name);
    if (n < 0) { err_at(line, "malformed parameters on //TMP"); n = 0; }
    check_keys(p, n, keys, line, "TMP");

    if ((v = getp(p, n, "scope")) != NULL) {
        if (strcasecmp(v, "job") == 0)       scope = SCOPE_JOB;
        else if (strcasecmp(v, "step") == 0) scope = SCOPE_STEP;
        else err_at(line, "scope= must be job or step, not '%s'", v);
    }
    if ((v = getp(p, n, "action")) != NULL) {
        if (strcasecmp(v, "overwrite") == 0)   append = 0;
        else if (strcasecmp(v, "append") == 0) append = 1;
        else err_at(line, "action= must be overwrite or append, not '%s'", v);
    }
    if ((v = getp(p, n, "delim")) != NULL) {
        if (!*v) err_at(line, "delim= needs a value");
        else delim = v;
    }

    t = new_tmp();
    idx = ntmps - 1;
    t->name = xstrdup(name ? name : "?");
    t->scope = scope;
    t->append = append;
    t->line = line;
    read_data(delim, &t->lines, &t->nlines, line);

    if (scope == SCOPE_STEP) {
        if (npending == cappending) {
            cappending = cappending ? cappending * 2 : 4;
            pending = xrealloc(pending, (size_t)cappending * sizeof *pending);
        }
        pending[npending++] = idx;
    }
}

static void parse_exe(char *rest, int line)
{
    static const char *keys[] = { "onerror", NULL };
    Param p[MAXPARAMS];
    char *name = next_word(&rest);
    char *last;
    const char *v;
    int idx, i, n;
    Step *s;

    idx = new_step();
    s = &steps[idx];
    s->line = line;
    s->name = xstrdup(name ? name : "?");
    s->cmd = xstrdup("true");

    for (i = 0; i < npending; i++) tmps[pending[i]].step = idx;
    npending = 0;

    if (!name) { err_at(line, "//EXE needs a step name and a quoted command"); return; }
    if (!valid_name(name, "", 64))
        err_at(line, "step name '%s' must be letters, digits, '_'", name);
    for (i = 0; i < idx; i++)
        if (strcasecmp(steps[i].name, name) == 0)
            err_at(line, "duplicate step name '%s' (first used on line %d)",
                   name, steps[i].line);

    while (isspace((unsigned char)*rest)) rest++;
    if (*rest != '"') { err_at(line, "the command must be in double quotes"); return; }
    last = strrchr(rest, '"');
    if (last == rest) { err_at(line, "unterminated command string"); return; }
    *last = 0;
    if (is_blank(rest + 1)) { err_at(line, "empty command"); return; }
    free(s->cmd);
    s->cmd = xstrdup(rest + 1);

    n = split_params(last + 1, p, MAXPARAMS);
    if (n < 0) { err_at(line, "malformed parameters on //EXE"); return; }
    check_keys(p, n, keys, line, "EXE");
    if ((v = getp(p, n, "onerror")) != NULL) {
        if (strcasecmp(v, "continue") == 0)  s->cont = 1;
        else if (strcasecmp(v, "stop") == 0) s->cont = 0;
        else err_at(line, "onerror= must be stop or continue, not '%s'", v);
    }
}

static void parse_def(char *rest, int line, int cur)
{
    static const char *keys[] = { "handle", "file", "tempfile", "inline",
                                  "mode", "disp", "delim", NULL };
    Param p[MAXPARAMS];
    const char *v, *delim = "//*";
    Def *d = NULL;
    Step *s = NULL;
    Def tmp;
    int n, i, sources = 0, mode_set = 0;
    char *end;

    memset(&tmp, 0, sizeof tmp);
    tmp.line = line;
    tmp.handle = -1;

    n = split_params(rest, p, MAXPARAMS);
    if (n < 0) { err_at(line, "malformed parameters on //DEF"); n = 0; }
    check_keys(p, n, keys, line, "DEF");

    if ((v = getp(p, n, "handle")) != NULL) {
        long h = strtol(v, &end, 10);
        if (!*v || *end || h < 0 || h > MAXHANDLE)
            err_at(line, "handle= must be a number from 0 to %d", MAXHANDLE);
        else tmp.handle = (int)h;
    } else err_at(line, "//DEF needs handle=");

    if ((v = getp(p, n, "file")) != NULL) {
        if (!*v) err_at(line, "file= needs a value");
        else { tmp.file = xstrdup(v); sources++; }
    }
    if ((v = getp(p, n, "tempfile")) != NULL) {
        if (!*v) err_at(line, "tempfile= needs a value");
        else { tmp.tempfile = xstrdup(v); sources++; }
    }
    if (getp(p, n, "inline") != NULL) { tmp.inl = 1; sources++; }
    if (sources != 1)
        err_at(line, "//DEF needs exactly one of file=, tempfile= or inline");

    if ((v = getp(p, n, "mode")) != NULL) {
        mode_set = 1;
        if (strcasecmp(v, "read") == 0)        tmp.mode = MODE_READ;
        else if (strcasecmp(v, "write") == 0)  tmp.mode = MODE_WRITE;
        else if (strcasecmp(v, "append") == 0) tmp.mode = MODE_APPEND;
        else err_at(line, "mode= must be read, write or append, not '%s'", v);
    }
    if (!mode_set)
        tmp.mode = (tmp.inl || tmp.handle == 0) ? MODE_READ : MODE_WRITE;
    if (tmp.inl && tmp.mode != MODE_READ)
        err_at(line, "inline data can only be read (mode=read)");

    if ((v = getp(p, n, "disp")) != NULL) {
        char *copy = xstrdup(v), *save = copy, *tok;
        if (!*v) err_at(line, "disp= needs a value");
        while ((tok = strsep(&save, ",")) != NULL) {
            if (strcasecmp(tok, "print") == 0)       tmp.disp |= DISP_PRINT;
            else if (strcasecmp(tok, "mail") == 0 ||
                     strcasecmp(tok, "email") == 0)  tmp.disp |= DISP_MAIL;
            else if (strcasecmp(tok, "keep") == 0)   tmp.disp |= DISP_KEEP;
            else if (strcasecmp(tok, "delete") == 0) tmp.disp |= DISP_DELETE;
            else err_at(line, "disp= values are print, mail, keep, delete, not '%s'", tok);
        }
        free(copy);
    }
    if ((v = getp(p, n, "delim")) != NULL) {
        if (!*v) err_at(line, "delim= needs a value");
        else delim = v;
    }

    /* Inline data must always be consumed, even if the DEF is bad,
     * so that the parser stays in step with the deck. */
    if (tmp.inl) read_data(delim, &tmp.lines, &tmp.nlines, line);

    if (cur < 0) {
        err_at(line, "//DEF before any //EXE (a DEF follows the step it belongs to)");
        return;
    }
    s = &steps[cur];
    for (i = 0; i < s->ndefs; i++)
        if (tmp.handle >= 0 && s->defs[i].handle == tmp.handle)
            err_at(line, "handle %d is already defined in step %s (line %d)",
                   tmp.handle, s->name, s->defs[i].line);
    d = new_def(s);
    *d = tmp;
    if (d->inl) {
        char nm[200];
        snprintf(nm, sizeof nm, "%s.in%d", s->name, d->handle);
        d->inname = xstrdup(nm);
    }
}

static void parse_deck(void)
{
    int seen_job = 0, seen_end = 0, stray = 0, cur = -1, i;
    ssize_t len;

    while ((len = getline(&lbuf, &lcap, dfp)) != -1) {
        char *p, *cmd;
        lineno++;
        strip_eol(lbuf);
        if (is_blank(lbuf)) continue;
        if (seen_end) {
            if (!stray++) err_at(lineno, "statements after //END are ignored");
            continue;
        }
        if (lbuf[0] != '/' || lbuf[1] != '/') {
            err_at(lineno, "unexpected data line (data belongs after //TMP or "
                   "an inline //DEF)");
            continue;
        }
        p = lbuf + 2;
        cmd = next_word(&p);
        if (!cmd) { err_at(lineno, "empty statement"); continue; }

        if (!seen_job && strcasecmp(cmd, "JOB") != 0 &&
            strcasecmp(cmd, "REM") != 0) {
            err_at(lineno, "the first statement must be //JOB");
            seen_job = 1;
        }

        if (strcasecmp(cmd, "JOB") == 0) {
            if (seen_job && job.line) err_at(lineno, "duplicate //JOB");
            else { seen_job = 1; parse_job(p, lineno); }
        } else if (strcasecmp(cmd, "REM") == 0) {
            /* comment */
        } else if (strcasecmp(cmd, "TMP") == 0) {
            parse_tmp(p, lineno);
        } else if (strcasecmp(cmd, "EXE") == 0) {
            parse_exe(p, lineno);
            cur = nsteps - 1;
        } else if (strcasecmp(cmd, "DEF") == 0) {
            parse_def(p, lineno, cur);
        } else if (strcasecmp(cmd, "END") == 0) {
            if (!is_blank(p)) err_at(lineno, "//END takes no parameters");
            seen_end = 1;
        } else if (strcmp(cmd, "*") == 0) {
            err_at(lineno, "stray //* terminator (no //TMP or inline //DEF is open)");
        } else {
            err_at(lineno, "unknown statement //%s", cmd);
        }
    }

    for (i = 0; i < npending; i++)
        err_at(tmps[pending[i]].line,
               "TMP '%s' has scope=step but no //EXE follows it",
               tmps[pending[i]].name);
    if (!seen_end) err_at(lineno ? lineno : 1, "missing //END");
    if (!job.line && !nerrors) err_at(1, "missing //JOB");
    if (nsteps == 0) err_at(lineno ? lineno : 1, "the deck has no //EXE steps");
}

/* ------------------------------------------------------------------ */
/* Validation (second pass, before anything runs)                      */
/* ------------------------------------------------------------------ */

static void validate(void)
{
    int i, j, k;

    if (job.user) {
        struct passwd *pw = getpwnam(job.user);
        if (!pw) err_at(job.line, "user '%s' does not exist", job.user);
        else {
            job.uid = pw->pw_uid;
            job.gid = pw->pw_gid;
            job.haveuid = 1;
            if (job.uid != getuid() && geteuid() != 0)
                err_at(job.line, "only root may run a job as another user (%s)",
                       job.user);
        }
    }

    if (job.disp == DISP_MAIL && job.print)
        warn_at(job.line, "print= is ignored when disp=mail (output is mailed)");

    for (i = 0; i < nsteps; i++) {
        Step *s = &steps[i];
        for (j = 0; j < s->ndefs; j++) {
            Def *d = &s->defs[j];
            if (d->tempfile) {
                int found = 0, step_scoped = 0, other = -1;
                for (k = 0; k < ntmps; k++) {
                    if (strcmp(tmps[k].name, d->tempfile) != 0) continue;
                    if (tmps[k].scope == SCOPE_JOB) found = 1;
                    else if (tmps[k].step == i) { found = 1; step_scoped = 1; }
                    else other = tmps[k].step;
                }
                if (!found) {
                    if (other >= 0)
                        err_at(d->line, "TMP '%s' has scope=step and belongs to "
                               "step %s, not %s", d->tempfile,
                               steps[other].name, s->name);
                    else
                        err_at(d->line, "tempfile=%s names no //TMP in this deck",
                               d->tempfile);
                } else if (step_scoped && d->disp)
                    err_at(d->line, "disp= cannot apply to a scope=step TMP "
                           "(it is removed when step %s ends)", s->name);
            }
            if (d->inl && d->disp)
                err_at(d->line, "disp= cannot apply to inline data");
            if ((d->disp & DISP_KEEP) && !d->inl &&
                (d->tempfile || (d->file && !is_abs(d->file))))
                warn_at(d->line, "disp=keep has no effect on a file inside the job "
                        "directory; copy it out with an //EXE step");
            if ((d->disp & DISP_DELETE) && d->file && is_abs(d->file) &&
                d->mode == MODE_READ)
                err_at(d->line, "disp=delete on an input file outside the job "
                       "directory is refused; use mode=write or mode=append");
        }
    }
}

/* ------------------------------------------------------------------ */
/* Script generation                                                   */
/* ------------------------------------------------------------------ */

static void shq(FILE *o, const char *s)
{
    fputc('\'', o);
    for (; *s; s++) {
        if (*s == '\'') fputs("'\\''", o);
        else fputc(*s, o);
    }
    fputc('\'', o);
}

/* A path as the target user's shell should see it: ~ expands to $HOME. */
static void emit_path(FILE *o, const char *p)
{
    if (p[0] == '~' && (p[1] == '/' || p[1] == 0)) {
        fputs("\"$HOME\"", o);
        if (p[1]) shq(o, p + 1);
    } else shq(o, p);
}

static void emit_defpath(FILE *o, const Def *d)
{
    if (d->file)          emit_path(o, d->file);
    else if (d->tempfile) shq(o, d->tempfile);
    else                  shq(o, d->inname);
}

/* Write 'lines' to the file 'name' using a quoted here-document whose
 * marker is guaranteed not to occur in the data. */
static void emit_heredoc(FILE *o, const char *name, char **lines, int n, int append)
{
    char mark[64];
    int i, clash;
    const char *op = append ? ">>" : ">";

    if (n == 0) {
        fprintf(o, ": %s ", op);
        shq(o, name);
        fputc('\n', o);
        return;
    }
    do {
        clash = 0;
        snprintf(mark, sizeof mark, "__SUBMIT_EOF_%d__", ++marker_counter);
        for (i = 0; i < n; i++)
            if (strcmp(lines[i], mark) == 0) { clash = 1; break; }
    } while (clash);

    fprintf(o, "cat %s ", op);
    shq(o, name);
    fprintf(o, " <<'%s'\n", mark);
    for (i = 0; i < n; i++) fprintf(o, "%s\n", lines[i]);
    fprintf(o, "%s\n", mark);
}

/* The print_file() shell function: the configured print_command, or lpr/lp. */
static void emit_print_file(FILE *o)
{
    const char *c = cfg.print_cmd;

    fputs("print_file() {                     # print_file FILE\n", o);
    if (!c) {
        fputs(
"    if command -v lpr >/dev/null 2>&1; then\n"
"        lpr ${PRINTQ:+-P \"$PRINTQ\"} \"$1\"\n"
"    else\n"
"        lp ${PRINTQ:+-d \"$PRINTQ\"} \"$1\"\n"
"    fi\n", o);
    } else {
        fputs("    ", o);
        for (; *c; c++) {
            if (c[0] == '%' && c[1] == 'f')      { fputs("\"$1\"", o); c++; }
            else if (c[0] == '%' && c[1] == 'q') { fputs("\"$PRINTQ\"", o); c++; }
            else if (c[0] == '%' && c[1] == '%') { fputc('%', o); c++; }
            else fputc(*c, o);
        }
        fputc('\n', o);
    }
    fputs("}\n\n", o);
}

static void emit_script(FILE *o)
{
    const char *printq = job.print ? job.print : cfg.printer;
    char tmpl[PATH_MAX];
    int i, j, k;

    fprintf(o, "#!/bin/bash\n"
               "# Generated by submit %s from %s -- edit the deck, not this file.\n",
            VERSION, deckname);
    fprintf(o, "umask %s\n", cfg.umask);
    fputs("JOBNAME=", o);  shq(o, job.name);        fputc('\n', o);
    fputs("PRINTQ=", o);   shq(o, printq ? printq : ""); fputc('\n', o);
    fputs("MAILTO=", o);
    if (job.user) shq(o, job.user);
    else fputs("\"$(id -un)\"", o);
    fputc('\n', o);

    if (job.cls == 'B') {
        fprintf(o,
            "\n# class B: wait until the load average is below %g\n"
            "while :; do\n"
            "    read -r LOADAVG _ < /proc/loadavg\n"
            "    awk -v l=\"$LOADAVG\" -v m=%g 'BEGIN { exit !(l < m) }' && break\n"
            "    sleep %d\n"
            "done\n",
            cfg.load_limit, cfg.load_limit, cfg.load_poll);
    }

    snprintf(tmpl, sizeof tmpl, "%s/%s.XXXXXX", cfg.tmpdir, job.name);
    fputs("\nJOBDIR=$(mktemp -d ", o);
    shq(o, tmpl);
    fputs(") || { echo \"submit: cannot create job directory\" >&2; exit 99; }\n", o);
    fprintf(o, "LOG=\"$JOBDIR/%s.LOG\"\n", job.name);
    fputs("MAILBODY=\"$JOBDIR/.mailbody\"\nJOB_T0=$SECONDS\n"
          "JOB_START=$(date '+%F %T')\n"
          "WORST=0\n", o);
    fprintf(o, "JOBCLASS='%c'\n", job.cls);
    fputs("DECK=", o);  shq(o, deckname);  fputs("\n\n", o);

    fputs(
"log() { echo \"$(date '+%F %T') $*\" >> \"$LOG\"; }\n"
"\n"
"\n", o);
    emit_print_file(o);
    fputs(
"do_print() {\n"
"    if [ -f \"$1\" ]; then\n"
"        print_file \"$1\" >> \"$LOG\" 2>&1 || log \"PRINT failed: $1\"\n"
"    else\n"
"        log \"PRINT skipped, no such file: $1\"\n"
"    fi\n"
"}\n"
"\n"
"mail_file() {                     # mail_file FILE SUBJECT\n"
"    if command -v mail >/dev/null 2>&1; then\n"
"        mail -s \"$2\" \"$MAILTO\" < \"$1\"\n"
"    elif command -v mailx >/dev/null 2>&1; then\n"
"        mailx -s \"$2\" \"$MAILTO\" < \"$1\"\n"
"    elif [ -x /usr/sbin/sendmail ]; then\n"
"        { printf 'To: %s\\nSubject: %s\\n\\n' \"$MAILTO\" \"$2\"; cat \"$1\"; } | /usr/sbin/sendmail -t\n"
"    else\n"
"        return 1\n"
"    fi\n"
"}\n"
"\n"
"add_mail() {                      # add_mail FILE [TITLE]: queue a file for the mail\n"
"    { echo \"===== ${2:-$1} =====\"\n"
"      if [ -f \"$1\" ]; then cat \"$1\"; else echo \"(no such file)\"; fi\n"
"      echo; } >> \"$MAILBODY\"\n"
"}\n"
"\n"
"do_mail() {                        # never lose the output if mail fails\n"
"    if ! mail_file \"$1\" \"$2\" >/dev/null 2>&1; then\n"
"        echo \"submit: could not mail the log to $MAILTO; log follows:\" >&2\n"
"        cat \"$1\" >&2\n"
"    fi\n"
"}\n"
"\n"
"make_banner() {                   # make_banner FILE RC: the job's banner page\n"
"    {\n"
"        echo; echo\n"
"        if command -v banner >/dev/null 2>&1; then\n"
"            banner \"$JOBNAME\"; echo; banner \"$(id -un)\"\n"
"        else\n"
"            echo \"  JOB   $JOBNAME\"; echo \"  USER  $(id -un)\"\n"
"        fi\n"
"        echo; echo\n"
"        echo \"  job      $JOBNAME\"\n"
"        echo \"  user     $(id -un)\"\n"
"        echo \"  class    $JOBCLASS\"\n"
"        echo \"  deck     $DECK\"\n"
"        echo \"  host     $(uname -n)\"\n"
"        echo \"  started  $JOB_START\"\n"
"        echo \"  ended    $(date '+%F %T')\"\n"
"        echo \"  elapsed  $((SECONDS - JOB_T0))s\"\n"
"        echo \"  rc       $2\"\n"
"        echo; echo\n"
"    } > \"$1\"\n"
"}\n"
"\n"
"run_step() {                       # run_step NAME FUNCTION\n"
"    local name=$1 fn=$2 t0=$SECONDS rc\n"
"    log \"STEP $name start\"\n"
"    ( \"$fn\" )                   # subshell: a step's exit/cd stays inside it\n"
"    rc=$?\n"
"    log \"STEP $name end rc=$rc elapsed=$((SECONDS - t0))s\"\n"
"    return $rc\n"
"}\n"
"\n"
"finish() {                         # always runs, even after a failure\n"
"    local rc=$?\n"
"    trap - EXIT\n"
"    cd \"$JOBDIR\" 2>/dev/null || cd /\n"
"    log \"JOB $JOBNAME end rc=$rc elapsed=$((SECONDS - JOB_T0))s\"\n"
"    { echo \"cpu times (user sys; shell, then children):\"; times; } >> \"$LOG\"\n",
          o);

    {
        int need_mail = (job.disp == DISP_MAIL);
        if (job.banner) {
            fputs("    make_banner .banner $rc\n", o);
            fputs(job.disp == DISP_MAIL ? "    add_mail .banner \"job banner\"\n"
                                        : "    do_print .banner\n", o);
        }
        for (i = 0; i < nsteps; i++)
            for (j = 0; j < steps[i].ndefs; j++) {
                Def *d = &steps[i].defs[j];
                int to_mail  = (d->disp & DISP_MAIL) ||
                               ((d->disp & DISP_PRINT) && job.disp == DISP_MAIL);
                int to_print = (d->disp & DISP_PRINT) && job.disp != DISP_MAIL;
                if (to_mail || to_print) {
                    fputs(to_mail ? "    add_mail " : "    do_print ", o);
                    emit_defpath(o, d);
                    fputc('\n', o);
                }
                if (to_mail) need_mail = 1;
            }
        if (job.disp == DISP_MAIL)
            fputs("    add_mail \"$LOG\" \"job log\"\n", o);
        else
            fputs("    do_print \"$LOG\"\n", o);
        if (need_mail)
            fputs("    do_mail \"$MAILBODY\" \"submit: job $JOBNAME rc=$rc\"\n", o);
    }
    for (i = 0; i < nsteps; i++)
        for (j = 0; j < steps[i].ndefs; j++) {
            Def *d = &steps[i].defs[j];
            if ((d->disp & DISP_DELETE) && d->file && is_abs(d->file)) {
                fputs("    rm -f ", o);
                emit_path(o, d->file);
                fputc('\n', o);
            }
        }
    fputs(
"    cd /\n"
"    rm -rf \"$JOBDIR\"\n"
"    exit $rc\n"
"}\n"
"\n"
"trap finish EXIT\n"
"trap 'exit 130' INT\n"
"trap 'exit 143' TERM\n"
"\n"
"cd \"$JOBDIR\" || exit 99\n"
"log \"JOB $JOBNAME start (user $(id -un))\"\n", o);

    /* job-scope TMP files, in deck order */
    for (k = 0; k < ntmps; k++)
        if (tmps[k].scope == SCOPE_JOB) {
            fprintf(o, "\n# TMP %s (scope=job, deck line %d)\n",
                    tmps[k].name, tmps[k].line);
            emit_heredoc(o, tmps[k].name, tmps[k].lines, tmps[k].nlines,
                         tmps[k].append);
        }

    for (i = 0; i < nsteps; i++) {
        Step *s = &steps[i];
        int has_h[MAXHANDLE + 1];
        memset(has_h, 0, sizeof has_h);

        fprintf(o, "\n# ---- step %d: %s (deck line %d)\n", i + 1, s->name, s->line);

        for (k = 0; k < ntmps; k++)
            if (tmps[k].scope == SCOPE_STEP && tmps[k].step == i)
                emit_heredoc(o, tmps[k].name, tmps[k].lines, tmps[k].nlines,
                             tmps[k].append);
        for (j = 0; j < s->ndefs; j++)
            if (s->defs[j].inl)
                emit_heredoc(o, s->defs[j].inname, s->defs[j].lines,
                             s->defs[j].nlines, 0);

        fprintf(o, "step_%s() {\n    %s\n}", s->name, s->cmd);

        for (j = 0; j < s->ndefs; j++) has_h[s->defs[j].handle] = 1;
        if (!has_h[0]) fputs(" 0</dev/null", o);
        if (!has_h[1]) { fputs(" 1>", o); fprintf(o, "'%s.out'", s->name); }
        for (j = 0; j < s->ndefs; j++) {
            Def *d = &s->defs[j];
            const char *op = d->mode == MODE_READ ? "<" :
                             d->mode == MODE_APPEND ? ">>" : ">";
            fprintf(o, " %d%s", d->handle, op);
            emit_defpath(o, d);
        }
        if (!has_h[2]) fputs(" 2>&1", o);
        fputc('\n', o);

        fprintf(o, "run_step %s step_%s\nrc=$?\n", s->name, s->name);

        {
            int any = 0;
            for (k = 0; k < ntmps; k++)
                if (tmps[k].scope == SCOPE_STEP && tmps[k].step == i) {
                    fputs(any++ ? " " : "rm -f ", o);
                    shq(o, tmps[k].name);
                }
            for (j = 0; j < s->ndefs; j++)
                if (s->defs[j].inl) {
                    fputs(any++ ? " " : "rm -f ", o);
                    shq(o, s->defs[j].inname);
                }
            if (any) fputc('\n', o);
        }

        if (s->cont)
            fprintf(o,
                "if [ $rc -ne 0 ]; then log \"STEP %s failed rc=$rc, continuing\"; "
                "[ $rc -gt $WORST ] && WORST=$rc; fi\n", s->name);
        else
            fprintf(o,
                "if [ $rc -ne 0 ]; then log \"JOB stopped: step %s failed rc=$rc\"; "
                "exit $rc; fi\n", s->name);
    }

    fputs("\nlog \"all steps complete\"\nexit $WORST\n", o);
}

/* ------------------------------------------------------------------ */
/* Running the generated script                                        */
/* ------------------------------------------------------------------ */

static int run_script(const char *path)
{
    pid_t pid;
    int status;
    int other = job.haveuid && job.uid != getuid();

    pid = fork();
    if (pid < 0) { perror("submit: fork"); return 1; }
    if (pid == 0) {
        if (other) {
            char cmd[PATH_MAX + 32];
            snprintf(cmd, sizeof cmd, "/bin/bash %s", path);
            execlp("runuser", "runuser", "-s", "/bin/bash", "-l", job.user,
                   "-c", cmd, (char *)NULL);
            perror("submit: runuser");
        } else {
            execl("/bin/bash", "bash", path, (char *)NULL);
            perror("submit: /bin/bash");
        }
        _exit(127);
    }
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) { perror("submit: waitpid"); return 1; }
    if (WIFEXITED(status))   return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
}

static void usage(void)
{
    fputs("usage: submit [-n] [-c] [-o script] deckfile\n"
          "  -n  print the generated script, do not run it\n"
          "  -c  check the deck only\n"
          "  -o  write the generated script to a file, do not run it\n"
          "  -V  print the version\n", stderr);
}

int main(int argc, char **argv)
{
    int opt, to_stdout = 0, check_only = 0, rc;
    const char *outfile = NULL;
    FILE *out;
    char tmppath[] = "/tmp/submit.XXXXXX";
    const char *home;
    int run = 0;

    while ((opt = getopt(argc, argv, "nco:hV")) != -1) {
        switch (opt) {
        case 'n': to_stdout = 1; break;
        case 'c': check_only = 1; break;
        case 'o': outfile = optarg; break;
        case 'V': printf("submit %s\n", VERSION); return 0;
        default:  usage(); return 1;
        }
    }
    if (optind != argc - 1) { usage(); return 1; }
    deckname = argv[optind];

    dfp = fopen(deckname, "r");
    if (!dfp) { fprintf(stderr, "submit: cannot open %s: %s\n", deckname,
                        strerror(errno)); return 1; }

    load_config(SYSTEM_RC);
    home = getenv("HOME");
    if (home) {
        char rcpath[PATH_MAX];
        snprintf(rcpath, sizeof rcpath, "%s/.submitrc", home);
        load_config(rcpath);
    }
    if (!cfg.tmpdir) cfg.tmpdir = xstrdup("/tmp");
    if (!cfg.umask)  cfg.umask  = xstrdup("077");

    parse_deck();
    fclose(dfp);
    if (!nerrors) validate();
    if (nerrors) {
        fprintf(stderr, "submit: %d error(s) in %s; job not run\n",
                nerrors, deckname);
        return 2;
    }
    if (check_only) {
        fprintf(stderr, "submit: %s is a valid deck (%d step%s%s)\n", deckname,
                nsteps, nsteps == 1 ? "" : "s",
                nwarnings ? ", with warnings" : "");
        return 0;
    }

    if (to_stdout) {
        out = stdout;
    } else if (outfile) {
        out = fopen(outfile, "w");
        if (!out) { fprintf(stderr, "submit: cannot write %s: %s\n", outfile,
                            strerror(errno)); return 1; }
    } else {
        int fd = mkstemp(tmppath);
        if (fd < 0) { perror("submit: mkstemp"); return 1; }
        out = fdopen(fd, "w");
        if (!out) { perror("submit: fdopen"); return 1; }
        run = 1;
    }

    emit_script(out);
    if (out != stdout) {
        if (fclose(out) != 0) { perror("submit: writing script"); return 1; }
    } else fflush(out);

    if (outfile) chmod(outfile, 0755);
    if (!run) return 0;

    if (job.haveuid && job.uid != getuid() && chown(tmppath, job.uid, job.gid) != 0) {
        perror("submit: chown script");
        unlink(tmppath);
        return 1;
    }
    rc = run_script(tmppath);
    unlink(tmppath);
    return rc;
}
