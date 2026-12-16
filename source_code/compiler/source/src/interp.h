#ifndef LTNG_INTERP_H
#define LTNG_INTERP_H

#include "ltng.h"

int ltng_interp_run(Program *program, ErrorState *errors, const char *source, const char *source_path);

#endif
