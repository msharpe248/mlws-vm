/* asm.h - MLWSVM assembler entry points. */
#ifndef MLWSVM_ASM_H
#define MLWSVM_ASM_H

#include "../core/module.h"

/* Assemble a .masm file into a Module. `default_name` is used when the source
 * has no `.module` directive. Include files are searched in the including
 * file's directory and then in libpaths. */
Module *assemble_file(const char *path, const char *default_name, const char *const *libpaths, size_t nlib,
                      MlwsError *err);
/* The module cache needs both the files read (source first) and the paths
 * tried before finding an include. Pass a zeroed AsmDeps and free both
 * collections, including the strings in files, even on failure. */
typedef struct {
    StrVec files;
    StrMap missing;
} AsmDeps;
Module *assemble_file_deps(const char *path, const char *default_name, const char *const *libpaths, size_t nlib,
                           AsmDeps *deps, MlwsError *err);
/* Assemble source held in memory; `name` stands for the file in messages. */
Module *assemble_text(const char *name, const char *text, const char *default_name, const char *const *libpaths,
                      size_t nlib, MlwsError *err);
/* Run only the preprocessor and write the expanded source (for `mlwsvm asm -E`). */
bool preprocess_file(const char *path, const char *const *libpaths, size_t nlib, StrBuf *out, MlwsError *err);
/* Report likely mistakes on stderr as warnings (for `mlwsvm asm -W`; off by default). */
void asm_set_warnings(bool on);

#endif
