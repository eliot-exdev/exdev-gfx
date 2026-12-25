/**
 * Copyright 2022 Andre Geisler (andre@exdev.de)
 */

#include <exdevgfx/voxelspace.h>
#include <exdevgfx/helper.h>

#define EXDEVGFX2_LOG_LEVEL 2

#include <exdevgfx/logger.h>

#include <stdlib.h>
#include <assert.h>
#include <math.h>
#include <string.h>

// see: https://github.com/s-macke/VoxelSpace

#ifdef LOW_RESOLUTION
#define AUTO_HEIGHT_OVER_GROUND 10.f
#define SKY_TEXTURE_HEIGHT 208
#else
#define AUTO_HEIGHT_OVER_GROUND 20.f
#define SKY_TEXTURE_HEIGHT 300
#endif

void zones_init(zones_t *zones, const int size) {
    assert(zones);
    assert(size > 0);

    zones->zones = malloc(sizeof(zone_t) * size);
    zones->size = size;
}

void zones_deinit(zones_t *zones) {
    assert(zones);

    free(zones->zones);
    zones->zones = NULL;
    zones->size = 0;
}

void voxelspace_init(Voxelspace_t *v,
                     Framebuffer8Bit_t *height_map,
                     Framebuffer8Bit_t *color_map,
                     Framebuffer8Bit_t *fb,
                     const float scale_height,
                     const Color8Bit_t sky_color,
                     Framebuffer8Bit_t *sky_texture,
                     zones_t *zones) {
    assert(v);
    assert(height_map);
    assert(color_map);
    assert(fb);
    assert(zones);
    assert(scale_height > 0);

    assert(height_map->height == color_map->height);
    assert(height_map->width == color_map->width);

    heightmap_init_with_framebuffer(&v->heightmap, height_map, color_map);
    v->fb = fb;
    v->scale_height = scale_height;
    v->sky_color = sky_color;
    v->ybuffer = malloc(sizeof(int) * fb->width);
    v->sky_texture = sky_texture;
    v->zones = zones;
}

void voxelspace_deinit(Voxelspace_t *v) {
    assert(v);

    heightmap_deinit(&v->heightmap);
    free(v->ybuffer);
    v->ybuffer = NULL;
    v->fb = NULL;
    v->sky_texture = NULL;
    v->zones = NULL;
}

/**
 * Draw a terrain column, x_step pixels wide and n (> 0) pixels high, starting at dst.
 */
static inline void voxelspace_draw_column(Color8Bit_t *dst, const int fb_width, int n, const int x_step,
                                          const Color8Bit_t c) {
    switch (x_step) {
        case 1:
            do { dst[0] = c; dst += fb_width; } while (--n);
            break;
        case 2:
            do { dst[0] = c; dst[1] = c; dst += fb_width; } while (--n);
            break;
        case 4:
            do { dst[0] = c; dst[1] = c; dst[2] = c; dst[3] = c; dst += fb_width; } while (--n);
            break;
        case 8:
            do {
                dst[0] = c; dst[1] = c; dst[2] = c; dst[3] = c;
                dst[4] = c; dst[5] = c; dst[6] = c; dst[7] = c;
                dst += fb_width;
            } while (--n);
            break;
        default: {
            int s;
            do {
                for (s = 0; s < x_step; ++s) { dst[s] = c; }
                dst += fb_width;
            } while (--n);
            break;
        }
    }
}

static inline int voxelspace_log2_if_pow2(const int n) {
    int shift = 0;
    if (n <= 0 || (n & (n - 1)) != 0) {
        return -1;
    }
    while ((1 << shift) < n) { ++shift; }
    return shift;
}

// map coordinates are stepped in 16.16 fixed point
#define VOXEL_MAP_FRAC_BITS 16
#define VOXEL_MAP_ONE ((float) (1 << VOXEL_MAP_FRAC_BITS))

/**
 * Renders one line of the map (one z). LOOKUP_ is the expression yielding the HeightmapValue_t pointer
 * for the fixed point map coordinate (fx, fy). It is a macro so the map wrapping mode is decided once
 * per line instead of once per pixel (vbcc does not unswitch loops).
 */
#define VOXELSPACE_RENDER_LINE(LOOKUP_) \
    for (i = 0; i < fb_width; i += x_step) { \
        const HeightmapValue_t *value = (LOOKUP_); \
        int height_on_screen = base - (int) value->height * h_step; \
        height_on_screen = height_on_screen < 0 ? 0 : (height_on_screen >> h_bits); \
        const int ybuf = ybuffer[i]; \
        if (height_on_screen < ybuf) { \
            const int w = i < full_end ? x_step : fb_width - i; \
            int si; \
            voxelspace_draw_column(fb_buffer + height_on_screen * fb_width + i, fb_width, \
                                   ybuf - height_on_screen, w, value->color); \
            for (si = 0; si < w; ++si) { ybuffer[i + si] = height_on_screen; } \
        } \
        fx += (unsigned int) dfx; \
        fy += (unsigned int) dfy; \
    }

void voxelspace_render(const Vertex3d_t p,
                       const float rot,
                       const float horizon,
                       const float distance,
                       const Voxelspace_t *v) {
    // precalculate viewing angle parameters
    const float phi = deg_to_rad(rot);
    const float sinphi = (float) sin(phi);
    const float cosphi = (float) cos(phi);

    // hoist everything the compiler can not keep in registers because of possible aliasing
    Framebuffer8Bit_t *fb = v->fb;
    const int fb_width = fb->width;
    const int fb_height = fb->height;
    Color8Bit_t *const fb_buffer = fb->buffer;
    int *const ybuffer = v->ybuffer;
    const Heightmap_t *heightmap = &v->heightmap;
    const HeightmapValue_t *const hm_values = heightmap->values;
    const int hm_width = heightmap->width;
    const int hm_height = heightmap->height;
    const float scale_height = v->scale_height;
    const zone_t *const zones = v->zones->zones;
    const int num_zones = v->zones->size;
    const float inv_fb_width = 1.0f / (float) fb_width;

    // power of two maps (the usual case) wrap with a mask instead of a modulo
    const int hm_w_shift = voxelspace_log2_if_pow2(hm_width);
    const int hm_h_shift = voxelspace_log2_if_pow2(hm_height);
    const int pow2_map = hm_w_shift >= 0 && hm_h_shift >= 0 && hm_w_shift <= VOXEL_MAP_FRAC_BITS
                         && hm_h_shift <= VOXEL_MAP_FRAC_BITS;
    const unsigned int x_mask = (unsigned int) hm_width - 1u;
    // y index already multiplied by width: (fy >> (16 - w_shift)) & y_mask
    const int y_shift = pow2_map ? VOXEL_MAP_FRAC_BITS - hm_w_shift : 0;
    const unsigned int y_mask = pow2_map ? ((unsigned int) hm_height - 1u) << hm_w_shift : 0u;

    int i;

    // init ybuffer
    for (i = 0; i < fb_width; ++i) { ybuffer[i] = fb_height; }

    // render sky
    int x_shifted = -(int) (rot / 360.0f * (float) v->sky_texture->width);
    if (rot < 0) {
        x_shifted += v->sky_texture->width;
    }
    framebuffer_8bit_draw_framebuffer_shifted(fb, x_shifted, SKY_TEXTURE_HEIGHT, v->sky_texture);

    // auto height
    float height = p[2];
    if ((int) height < 0) {
        height = (float) heightmap_value_at_const(heightmap, (int) p[0], (int) p[1])->height + AUTO_HEIGHT_OVER_GROUND;
    }

    // wrap the camera position into the map, so fixed point coordinates stay small
    const float px = p[0] - (float) floor(p[0] / (float) hm_width) * (float) hm_width;
    const float py = p[1] - (float) floor(p[1] / (float) hm_height) * (float) hm_height;

    // fixed point precision for the projected height; reduce it if the values would overflow
    float z = 4.0f;
    int h_bits = 16;
    {
        const float max_step = scale_height / z;
        float max_val = (float) fabs(height * max_step) + (float) fabs(horizon) + 256.0f * max_step;
        while (h_bits > 0 && max_val * (float) (1 << h_bits) > 1073741824.0f) { --h_bits; }
    }
    const float h_one = (float) (1 << h_bits);

    log_debug("--> starting render round");
    const zone_t *current_zone = zones;

    while (z < distance) {
        log_debug_fmt("z=%f", z);

        // Find line on map. This calculation corresponds to a field of view of 90°
        const float pleft_x = (-cosphi * z - sinphi * z) + px;
        const float pleft_y = (sinphi * z - cosphi * z) + py;
        const float pright_x = (cosphi * z - sinphi * z) + px;
        const float pright_y = (-sinphi * z - cosphi * z) + py;

        // find current zone
        for (i = 1; i < num_zones; ++i) {
            if (z < zones[i].max_distance) {
                current_zone = zones + i;
                break;
            }
        }
        const int x_step = current_zone->x_step_size;

        // segment the line (fixed point, per x_step)
        const float step_f = (float) x_step * inv_fb_width * VOXEL_MAP_ONE;
        const int dfx = (int) ((pright_x - pleft_x) * step_f);
        const int dfy = (int) ((pright_y - pleft_y) * step_f);
        unsigned int fx = (unsigned int) (int) floor(pleft_x * VOXEL_MAP_ONE);
        unsigned int fy = (unsigned int) (int) floor(pleft_y * VOXEL_MAP_ONE);

        // height_on_screen = (height - h) / z * scale + horizon = base - h * h_step  (fixed point)
        const float inv_z = scale_height / z;
        const int base = (int) ((height * inv_z + horizon) * h_one);
        const int h_step = (int) (inv_z * h_one);

        // the last column may be narrower if the width is not a multiple of x_step
        const int full_end = fb_width - (fb_width % x_step);

        if (pow2_map) {
            VOXELSPACE_RENDER_LINE(
                    hm_values + (((fy >> y_shift) & y_mask) | ((fx >> VOXEL_MAP_FRAC_BITS) & x_mask)))
        } else {
            VOXELSPACE_RENDER_LINE(
                    hm_values + normalize_int((int) fy >> VOXEL_MAP_FRAC_BITS, hm_height) * hm_width
                    + normalize_int((int) fx >> VOXEL_MAP_FRAC_BITS, hm_width))
        }
        z += current_zone->dz;
    }
    log_debug("--> render round done!");
}
