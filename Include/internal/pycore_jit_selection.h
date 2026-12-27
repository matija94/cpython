#ifndef Py_INTERNAL_JIT_SELECTION_H
#define Py_INTERNAL_JIT_SELECTION_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#ifdef _Py_TIER2

/* Per-code-object JIT selection.
 *
 * A code object with _co_jit_disabled set never starts a trace. Its
 * instructions may still be recorded into a trace started elsewhere.
 *
 * PYTHON_JIT_BLOCKLIST=path     code objects to disable, one per line:
 *                               filename:qualname:firstlineno
 * PYTHON_JIT_SELECT_LOG=path    write decisions and trace counts to path.<pid>
 *
 * Only the main interpreter has selection state: the JIT is never enabled in
 * subinterpreters. */

typedef enum {
    _PyJit_TRIGGER_LOOP = 0,
    _PyJit_TRIGGER_ENTRY = 1,
    _PyJit_TRIGGER_SIDE_EXIT = 2,
    _PyJit_TRIGGER_COUNT = 3,
} _PyJitTrigger;

extern PyStatus _PyJitSelection_Init(PyInterpreterState *interp);
extern void _PyJitSelection_Fini(PyInterpreterState *interp);

/* Decide whether co may start traces. Called once, when co is initialized. */
extern bool _PyJitSelection_ShouldDisable(PyInterpreterState *interp,
                                          PyCodeObject *co);

extern void _PyJitSelection_RecordStart(PyInterpreterState *interp,
                                        PyCodeObject *co,
                                        _PyJitTrigger trigger);
extern void _PyJitSelection_RecordCompiled(PyInterpreterState *interp,
                                           PyCodeObject *co);

#endif  /* _Py_TIER2 */

#ifdef __cplusplus
}
#endif
#endif  /* !Py_INTERNAL_JIT_SELECTION_H */
