#include "Python.h"

#ifdef _Py_TIER2

#include "pycore_initconfig.h"    // _PyStatus_ERR()
#include "pycore_interp.h"        // PyInterpreterState
#include "pycore_jit_selection.h"
#include "pycore_pystate.h"       // _Py_IsMainInterpreter()

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#ifdef HAVE_UNISTD_H
#  include <unistd.h>             // getpid()
#endif
#ifdef MS_WINDOWS
#  include <process.h>            // getpid()
#endif

#define NBUCKETS 4096
#define MAX_LINE 8192

typedef struct blocklist_entry {
    struct blocklist_entry *next;
    char *filename;
    char *qualname;
    int firstlineno;
    unsigned long matches;
} blocklist_entry;

typedef struct log_record {
    struct log_record *next;
    char *filename;
    char *qualname;
    int firstlineno;
    bool disabled;
    unsigned long objects;
    unsigned long started[_PyJit_TRIGGER_COUNT];
    unsigned long compiled;
} log_record;

struct _PyJitSelection {
    char *blocklist_path;
    char *log_path;
    blocklist_entry *blocklist[NBUCKETS];
    log_record *log[NBUCKETS];
};

static char *
raw_strdup(const char *s)
{
    size_t size = strlen(s) + 1;
    char *copy = PyMem_RawMalloc(size);
    if (copy != NULL) {
        memcpy(copy, s, size);
    }
    return copy;
}

static size_t
bucket_for_line(int firstlineno)
{
    return (size_t)(unsigned int)firstlineno % NBUCKETS;
}


/* Blocklist */

// Split "filename:qualname:firstlineno" in place, from the right, because
// filenames may contain colons.
static bool
split_identity(char *line, char **qualname, int *firstlineno)
{
    char *line_sep = strrchr(line, ':');
    if (line_sep == NULL || line_sep[1] < '0' || line_sep[1] > '9') {
        return false;
    }
    char *end;
    errno = 0;
    long value = strtol(line_sep + 1, &end, 10);
    if (*end != '\0' || errno != 0 || value > INT_MAX) {
        return false;
    }
    *line_sep = '\0';
    char *name_sep = strrchr(line, ':');
    if (name_sep == NULL || name_sep == line || name_sep[1] == '\0') {
        return false;
    }
    *name_sep = '\0';
    *qualname = name_sep + 1;
    *firstlineno = (int)value;
    return true;
}

static PyStatus
add_blocklist_entry(struct _PyJitSelection *sel, char *line)
{
    char *qualname;
    int firstlineno;
    if (!split_identity(line, &qualname, &firstlineno)) {
        return _PyStatus_ERR("PYTHON_JIT_BLOCKLIST: invalid line, expected "
                             "filename:qualname:firstlineno");
    }
    blocklist_entry *entry = PyMem_RawCalloc(1, sizeof(*entry));
    if (entry == NULL) {
        return _PyStatus_NO_MEMORY();
    }
    size_t bucket = bucket_for_line(firstlineno);
    entry->next = sel->blocklist[bucket];
    sel->blocklist[bucket] = entry;
    entry->firstlineno = firstlineno;
    entry->filename = raw_strdup(line);
    entry->qualname = raw_strdup(qualname);
    if (entry->filename == NULL || entry->qualname == NULL) {
        return _PyStatus_NO_MEMORY();
    }
    return _PyStatus_OK();
}

static PyStatus
load_blocklist(struct _PyJitSelection *sel)
{
    FILE *fp = fopen(sel->blocklist_path, "r");
    if (fp == NULL) {
        return _PyStatus_ERR("PYTHON_JIT_BLOCKLIST: cannot open file");
    }
    char line[MAX_LINE];
    PyStatus status = _PyStatus_OK();
    while (fgets(line, sizeof(line), fp) != NULL) {
        size_t len = strlen(line);
        if (len == sizeof(line) - 1 && line[len - 1] != '\n') {
            status = _PyStatus_ERR("PYTHON_JIT_BLOCKLIST: line too long");
            break;
        }
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0 || line[0] == '#') {
            continue;
        }
        status = add_blocklist_entry(sel, line);
        if (_PyStatus_EXCEPTION(status)) {
            break;
        }
    }
    if (!_PyStatus_EXCEPTION(status) && ferror(fp)) {
        status = _PyStatus_ERR("PYTHON_JIT_BLOCKLIST: cannot read file");
    }
    fclose(fp);
    return status;
}

static bool
is_path_separator(char c)
{
#ifdef MS_WINDOWS
    return c == '/' || c == '\\';
#else
    return c == '/';
#endif
}

// An entry matches the whole filename or a suffix that starts at a path
// component, so lists do not depend on where a package is installed.
static bool
filename_matches(const char *filename, const char *pattern)
{
    size_t flen = strlen(filename);
    size_t plen = strlen(pattern);
    if (plen > flen || strcmp(filename + flen - plen, pattern) != 0) {
        return false;
    }
    return plen == flen || is_path_separator(filename[flen - plen - 1]);
}


/* Identity of a code object as UTF-8. Undecodable filenames are escaped. */

static PyObject *
as_utf8_bytes(PyObject *str)
{
    return PyUnicode_AsEncodedString(str, "utf-8", "backslashreplace");
}

static bool
is_blocklisted(struct _PyJitSelection *sel, PyCodeObject *co)
{
    bool found = false;
    blocklist_entry *entry = sel->blocklist[bucket_for_line(co->co_firstlineno)];
    for (; entry != NULL; entry = entry->next) {
        if (entry->firstlineno != co->co_firstlineno ||
            !PyUnicode_EqualToUTF8(co->co_qualname, entry->qualname))
        {
            continue;
        }
        PyObject *filename = as_utf8_bytes(co->co_filename);
        if (filename == NULL) {
            PyErr_Clear();
            continue;
        }
        if (filename_matches(PyBytes_AS_STRING(filename), entry->filename)) {
            entry->matches++;
            found = true;
        }
        Py_DECREF(filename);
    }
    return found;
}


/* Log */

static log_record *
new_log_record(PyCodeObject *co)
{
    PyObject *filename = as_utf8_bytes(co->co_filename);
    PyObject *qualname = as_utf8_bytes(co->co_qualname);
    log_record *rec = NULL;
    if (filename != NULL && qualname != NULL) {
        rec = PyMem_RawCalloc(1, sizeof(*rec));
    }
    if (rec != NULL) {
        rec->filename = raw_strdup(PyBytes_AS_STRING(filename));
        rec->qualname = raw_strdup(PyBytes_AS_STRING(qualname));
        rec->firstlineno = co->co_firstlineno;
        rec->disabled = co->_co_jit_disabled;
        if (rec->filename == NULL || rec->qualname == NULL) {
            PyMem_RawFree(rec->filename);
            PyMem_RawFree(rec->qualname);
            PyMem_RawFree(rec);
            rec = NULL;
        }
    }
    Py_XDECREF(filename);
    Py_XDECREF(qualname);
    if (rec == NULL) {
        PyErr_Clear();
    }
    return rec;
}

static log_record *
get_log_record(PyInterpreterState *interp, PyCodeObject *co)
{
    struct _PyJitSelection *sel = interp->jit_selection;
    if (sel == NULL || sel->log_path == NULL) {
        return NULL;
    }
    size_t bucket = bucket_for_line(co->co_firstlineno);
    for (log_record *rec = sel->log[bucket]; rec != NULL; rec = rec->next) {
        if (rec->firstlineno == co->co_firstlineno &&
            PyUnicode_EqualToUTF8(co->co_qualname, rec->qualname) &&
            PyUnicode_EqualToUTF8(co->co_filename, rec->filename))
        {
            return rec;
        }
    }
    log_record *rec = new_log_record(co);
    if (rec != NULL) {
        rec->next = sel->log[bucket];
        sel->log[bucket] = rec;
    }
    return rec;
}

static bool
is_worth_logging(const log_record *rec)
{
    return rec->disabled
        || rec->started[_PyJit_TRIGGER_LOOP] != 0
        || rec->started[_PyJit_TRIGGER_ENTRY] != 0
        || rec->started[_PyJit_TRIGGER_SIDE_EXIT] != 0;
}

static void
write_log(PyInterpreterState *interp, struct _PyJitSelection *sel)
{
    size_t size = strlen(sel->log_path) + 32;
    char *path = PyMem_RawMalloc(size);
    if (path == NULL) {
        return;
    }
    // One file per process: benchmark runners spawn many workers.
    PyOS_snprintf(path, size, "%s.%ld", sel->log_path, (long)getpid());
    FILE *fp = fopen(path, "w");
    if (fp == NULL) {
        fprintf(stderr, "PYTHON_JIT_SELECT_LOG: cannot write %s\n", path);
        PyMem_RawFree(path);
        return;
    }
    fprintf(fp, "# jit_enabled=%d\n", interp->jit);
    fprintf(fp, "# blocklist=%s\n",
            sel->blocklist_path != NULL ? sel->blocklist_path : "");
    fprintf(fp, "status\tfilename\tqualname\tfirstlineno\tobjects\t"
                "started_loop\tstarted_entry\tstarted_side_exit\tcompiled\n");
    for (size_t i = 0; i < NBUCKETS; i++) {
        for (log_record *rec = sel->log[i]; rec != NULL; rec = rec->next) {
            if (!is_worth_logging(rec)) {
                continue;
            }
            fprintf(fp, "%s\t%s\t%s\t%d\t%lu\t%lu\t%lu\t%lu\t%lu\n",
                    rec->disabled ? "disabled" : "allowed",
                    rec->filename, rec->qualname, rec->firstlineno,
                    rec->objects,
                    rec->started[_PyJit_TRIGGER_LOOP],
                    rec->started[_PyJit_TRIGGER_ENTRY],
                    rec->started[_PyJit_TRIGGER_SIDE_EXIT],
                    rec->compiled);
        }
    }
    for (size_t i = 0; i < NBUCKETS; i++) {
        for (blocklist_entry *e = sel->blocklist[i]; e != NULL; e = e->next) {
            if (e->matches == 0) {
                fprintf(fp, "unmatched\t%s\t%s\t%d\t0\t0\t0\t0\t0\n",
                        e->filename, e->qualname, e->firstlineno);
            }
        }
    }
    fclose(fp);
    PyMem_RawFree(path);
}


/* Interface */

static void
free_selection(struct _PyJitSelection *sel)
{
    for (size_t i = 0; i < NBUCKETS; i++) {
        for (blocklist_entry *e = sel->blocklist[i]; e != NULL; ) {
            blocklist_entry *next = e->next;
            PyMem_RawFree(e->filename);
            PyMem_RawFree(e->qualname);
            PyMem_RawFree(e);
            e = next;
        }
        for (log_record *rec = sel->log[i]; rec != NULL; ) {
            log_record *next = rec->next;
            PyMem_RawFree(rec->filename);
            PyMem_RawFree(rec->qualname);
            PyMem_RawFree(rec);
            rec = next;
        }
    }
    PyMem_RawFree(sel->blocklist_path);
    PyMem_RawFree(sel->log_path);
    PyMem_RawFree(sel);
}

static PyStatus
copy_env(const char *name, char **result)
{
    const char *value = Py_GETENV(name);
    *result = NULL;
    if (value != NULL) {
        *result = raw_strdup(value);
        if (*result == NULL) {
            return _PyStatus_NO_MEMORY();
        }
    }
    return _PyStatus_OK();
}

PyStatus
_PyJitSelection_Init(PyInterpreterState *interp)
{
    interp->jit_selection = NULL;
    if (!_Py_IsMainInterpreter(interp)) {
        return _PyStatus_OK();
    }
    struct _PyJitSelection *sel = PyMem_RawCalloc(1, sizeof(*sel));
    if (sel == NULL) {
        return _PyStatus_NO_MEMORY();
    }
    PyStatus status = copy_env("PYTHON_JIT_BLOCKLIST", &sel->blocklist_path);
    if (!_PyStatus_EXCEPTION(status)) {
        status = copy_env("PYTHON_JIT_SELECT_LOG", &sel->log_path);
    }
    if (!_PyStatus_EXCEPTION(status) && sel->blocklist_path != NULL) {
        // A list that is only partly applied would silently spoil an
        // experiment, so any problem with it is fatal.
        status = load_blocklist(sel);
    }
    if (_PyStatus_EXCEPTION(status) ||
        (sel->blocklist_path == NULL && sel->log_path == NULL))
    {
        free_selection(sel);
        return status;
    }
    interp->jit_selection = sel;
    return status;
}

void
_PyJitSelection_Fini(PyInterpreterState *interp)
{
    struct _PyJitSelection *sel = interp->jit_selection;
    if (sel == NULL) {
        return;
    }
    if (sel->log_path != NULL) {
        write_log(interp, sel);
    }
    interp->jit_selection = NULL;
    free_selection(sel);
}

bool
_PyJitSelection_ShouldDisable(PyInterpreterState *interp, PyCodeObject *co)
{
    struct _PyJitSelection *sel = interp->jit_selection;
    if (sel == NULL) {
        return false;
    }
    co->_co_jit_disabled = is_blocklisted(sel, co);
    log_record *rec = get_log_record(interp, co);
    if (rec != NULL) {
        rec->objects++;
    }
    return co->_co_jit_disabled;
}

void
_PyJitSelection_RecordStart(PyInterpreterState *interp, PyCodeObject *co,
                            _PyJitTrigger trigger)
{
    log_record *rec = get_log_record(interp, co);
    if (rec != NULL) {
        rec->started[trigger]++;
    }
}

void
_PyJitSelection_RecordCompiled(PyInterpreterState *interp, PyCodeObject *co)
{
    log_record *rec = get_log_record(interp, co);
    if (rec != NULL) {
        rec->compiled++;
    }
}

#endif  /* _Py_TIER2 */
