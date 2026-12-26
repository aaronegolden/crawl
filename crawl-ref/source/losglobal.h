#pragma once

#include "los-type.h"

void invalidate_los_around(const coord_def& p);
void invalidate_los();

bool cell_see_cell(const coord_def& p, const coord_def& q, los_type l);

#ifdef MULTIPLAYER
struct mp_globallos_ctx;
mp_globallos_ctx* mp_create_globallos();
void mp_destroy_globallos(mp_globallos_ctx* ctx);
void mp_set_globallos(mp_globallos_ctx* ctx);
mp_globallos_ctx* mp_get_globallos();
#endif
