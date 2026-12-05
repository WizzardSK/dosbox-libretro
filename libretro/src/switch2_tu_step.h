/* Switch 2 (libounce) diagnostics: force-included into every file of the
 * core, it writes the file's name to the steps file when the library's
 * initialisers reach it; the last name written is where a crash in a static
 * initialiser happened. */
#ifndef SWITCH2_TU_STEP_H
#define SWITCH2_TU_STEP_H
#ifdef __cplusplus
extern "C"
#endif
void switch2StepC(const char *step);
__attribute__((constructor)) static void switch2TuStep(void)
{
    switch2StepC(__BASE_FILE__);
}
#endif
