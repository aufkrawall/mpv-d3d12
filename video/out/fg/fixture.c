/*
 * Frame generation: shared numerical-validation fixture reader.
 *
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include <stdio.h>
#include <string.h>

#include "mpv_talloc.h"

#include "fixture.h"

#define FIXTURE_MAGIC "FGFIX002"
#define FIXTURE_HEADER 28

void fg_fixture_unload(struct fg_fixture *f)
{
    if (!f)
        return;
    talloc_free(f->blob);
    *f = (struct fg_fixture) {0};
}

bool fg_fixture_load(struct fg_ops *ops, const char *path,
                     struct fg_fixture *f)
{
    *f = (struct fg_fixture) {0};

    // Plain stdio on purpose: this is a developer validation path, and using
    // mpv's stream layer would mean threading an mpv_global through the tensor
    // API for no playback benefit.
    FILE *fh = fopen(path, "rb");
    if (!fh) {
        MP_ERR(ops, "frame generation: cannot open fixture %s\n", path);
        return false;
    }
    fseek(fh, 0, SEEK_END);
    long len = ftell(fh);
    fseek(fh, 0, SEEK_SET);
    if (len <= 0 || len > (256 << 20)) {
        fclose(fh);
        MP_ERR(ops, "frame generation: fixture %s has a bad size\n", path);
        return false;
    }
    f->blob = talloc_size(NULL, len);
    size_t nread = fread(f->blob, 1, len, fh);
    fclose(fh);
    if (nread != (size_t) len) {
        MP_ERR(ops, "frame generation: short read on %s\n", path);
        fg_fixture_unload(f);
        return false;
    }
    f->size = len;

    if (f->size < FIXTURE_HEADER ||
        memcmp(f->blob, FIXTURE_MAGIC, 8) != 0)
    {
        MP_ERR(ops, "frame generation: %s is not a validation fixture\n", path);
        goto fail;
    }

    const uint8_t *p = f->blob;
    memcpy(&f->w, p + 8, 4);
    memcpy(&f->h, p + 12, 4);
    memcpy(&f->timestep, p + 16, 4);
    memcpy(&f->scale, p + 20, 4);
    memcpy(&f->flow_div, p + 24, 4);
    if (!f->w || !f->h || f->flow_div < 1) {
        MP_ERR(ops, "frame generation: fixture %s has invalid dimensions or "
                    "flow divisor\n", path);
        goto fail;
    }

    if ((size_t) f->w > SIZE_MAX / f->h / 3) {
        MP_ERR(ops, "frame generation: fixture %s dimensions overflow\n", path);
        goto fail;
    }
    f->plane = (size_t) f->w * f->h * 3;
    if (f->plane > (SIZE_MAX - FIXTURE_HEADER) / (3 * sizeof(float)) ||
        f->size < FIXTURE_HEADER + f->plane * 3 * sizeof(float))
    {
        MP_ERR(ops, "frame generation: fixture %s is truncated\n", path);
        goto fail;
    }
    f->img0 = (const float *) (p + FIXTURE_HEADER);
    f->img1 = f->img0 + f->plane;
    f->expected = f->img1 + f->plane;
    return true;

fail:
    fg_fixture_unload(f);
    return false;
}
