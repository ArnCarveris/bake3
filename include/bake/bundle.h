#ifndef BAKE3_BUNDLE_H
#define BAKE3_BUNDLE_H

#include "bake/context.h"

int bake_bundle_prepare_for_project(bake_context_t *ctx, bake_project_cfg_t *cfg);
int bake_bundle_update_command(bake_context_t *ctx);
/* Whether id is a bundle that bake fetches, not one with a path, which is a bake project */
bool bake_bundle_is_fetched(const bake_project_cfg_t *cfg, const char *id);
char* bake_bundle_cargo_command(
    const bake_bundle_t *bundle,
    const char *src_dir,
    const char *build_dir,
    const char *mode);
char* bake_bundle_cargo_profile_dir(const char *mode);

#endif
