#ifndef HAKIOS_APPGL_H
#define HAKIOS_APPGL_H

#include <stdint.h>

#include "hakios.gl.h"

struct hakios_gl *hakios_gl_create_shared(int version, struct hakios_gl *share);
int hakios_gl_is_current(const struct hakios_gl *gl);
int hakios_gl_has_current(void);
int hakios_gl_copy(struct hakios_gl *gl, unsigned renderbuffer, unsigned texture, int flip);

#endif
