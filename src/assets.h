#ifndef VC_ASSETS_H
#define VC_ASSETS_H

#include <stddef.h>

struct vc_asset {
    const char *path, *mime;
    const unsigned char *data;
    size_t size;
};

extern const struct vc_asset vc_assets[];
#endif
