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

// void zones_init(zones_t *zones, const int size) {
//     assert(zones);
//     assert(size > 0);
//
//     zones->zones = malloc(sizeof(zone_t) * size);
//     zones->size = size;
// }
//
// void zones_deinit(zones_t *zones) {
//     assert(zones);
//
//     free(zones->zones);
//     zones->zones = NULL;
//     zones->size = 0;
// }

void voxelspace_init(Voxelspace_t *v,
                     Framebuffer8Bit_t *height_map,
                     Framebuffer8Bit_t *color_map,
                     Framebuffer8Bit_t *fb,
                     const float scale_height,
                     const Color8Bit_t sky_color,
                     Framebuffer8Bit_t *sky_texture) {
    assert(v);
    assert(height_map);
    assert(color_map);
    assert(fb);
    // assert(zones);
    assert(scale_height > 0);

    assert(height_map->height == color_map->height);
    assert(height_map->width == color_map->width);

    heightmap_init_with_framebuffer(&v->heightmap, height_map, color_map);
    v->fb = fb;
    v->scale_height = scale_height;
    v->sky_color = sky_color;
    v->ybuffer = malloc(sizeof(int) * fb->width);
    v->sky_texture = sky_texture;
    // v->zones = zones;
}

void voxelspace_deinit(Voxelspace_t *v) {
    assert(v);

    heightmap_deinit(&v->heightmap);
    free(v->ybuffer);
    v->ybuffer = NULL;
    v->fb = NULL;
    v->sky_texture = NULL;
    // v->zones = NULL;
}


// fractional bits of the map coordinates, map sizes must be smaller than 32768
#define MAP_FRAC_BITS 16
#define MAP_FRAC_ONE (1 << MAP_FRAC_BITS)

// fractional bits of the projected height, leaves 17 bits for the screen position
#define SCREEN_FRAC_BITS 14
#define SCREEN_FRAC_ONE ((float) (1 << SCREEN_FRAC_BITS))

#define is_power_of_two(n) (((n) & ((n) - 1)) == 0)

// wrap f into [0, size) and convert it to fixed point
static inline unsigned int wrap_to_fixed(const float f, const int size) {
    int i = (int) f;
    if ((float) i > f) {
        --i; // floor for negative values
    }
    int frac = (int) ((f - (float) i) * (float) MAP_FRAC_ONE);
    if (frac >= MAP_FRAC_ONE) {
        frac = MAP_FRAC_ONE - 1; // tiny negative values are rounded up to 1.0
    }
    return ((unsigned int) normalize_int(i, size) << MAP_FRAC_BITS) + (unsigned int) frac;
}

// render front to back, use_mask must be a compile time constant to get two specialized loops
static inline void render_terrain(const Vertex3d_t p, const float height, const float sinphi, const float cosphi, const float horizon, const float distance,
                                  const Voxelspace_t *v, const int use_mask, const float dz) {
    // local copies: writing pixels may alias everything reachable by v
    const HeightmapValue_t *values = v->heightmap.values;
    const int map_width = v->heightmap.width;
    const int map_height = v->heightmap.height;
    const unsigned int x_mask = map_width - 1;
    const unsigned int y_mask = map_height - 1;
    const unsigned int x_end = (unsigned int) map_width << MAP_FRAC_BITS;
    const unsigned int y_end = (unsigned int) map_height << MAP_FRAC_BITS;
    Color8Bit_t *buffer = v->fb->buffer;
    const int fb_width = v->fb->width;
    int *ybuffer = v->ybuffer;
    const float step_scale = 2.0f / (float) fb_width;

    for (float z = 4.0f; z < distance; z += dz) {
        // Find line on map. This calculation corresponds to a field of view of 90°
        unsigned int x = wrap_to_fixed((-cosphi - sinphi) * z + p[0], map_width);
        unsigned int y = wrap_to_fixed((sinphi - cosphi) * z + p[1], map_height);

        // segment the line, negative steps are wrapped to positive ones
        const unsigned int dx = wrap_to_fixed(cosphi * z * step_scale, map_width);
        const unsigned int dy = wrap_to_fixed(-sinphi * z * step_scale, map_height);

        // projection of this slice: height on screen = base - map height * scale
        const float scale = v->scale_height / z * SCREEN_FRAC_ONE;
        const int scale_fixed = (int) (scale + 0.5f);
        const int base_fixed = (int) (height * scale + horizon * SCREEN_FRAC_ONE);

        for (int i = 0; i < fb_width; ++i) {
            const unsigned int map_x = x >> MAP_FRAC_BITS;
            const unsigned int map_y = y >> MAP_FRAC_BITS;
            const HeightmapValue_t *value = use_mask ? values + (map_y & y_mask) * map_width + (map_x & x_mask) : values + map_y * map_width + map_x;

            // calc height on screen
            int height_on_screen = (base_fixed - value->height * scale_fixed) >> SCREEN_FRAC_BITS;

            // render
            const int bottom = ybuffer[i];
            if (height_on_screen < bottom) {
                if (height_on_screen < 0) {
                    height_on_screen = 0;
                }
                const Color8Bit_t color = value->color;
                Color8Bit_t *dst = buffer + height_on_screen * fb_width + i;
                for (int n = bottom - height_on_screen; n > 0; --n) {
                    *dst = color;
                    dst += fb_width;
                }
                ybuffer[i] = height_on_screen;
            }

            // next step
            x += dx;
            y += dy;
            if (!use_mask) {
                if (x >= x_end) { x -= x_end; }
                if (y >= y_end) { y -= y_end; }
            }
        }
    }
}

void voxelspace_render(const Vertex3d_t p,
                       const float rot,
                       const float horizon,
                       const float distance,
                       const Voxelspace_t *v,
                       const float dz) {
    // precalculate viewing angle parameters
    const float phi = deg_to_rad(rot);
    const float sinphi = sin(phi);
    const float cosphi = cos(phi);

    // init ybuffer
    for (int i = 0; i < v->fb->width; ++i) { v->ybuffer[i] = v->fb->height; }

    // render sky
    int x_shifted = -(int) (rot / 360.0f * (float) v->sky_texture->width);
    if (rot < 0) {
        x_shifted += v->sky_texture->width;
    }
    framebuffer_8bit_draw_framebuffer_shifted(v->fb, x_shifted, SKY_TEXTURE_HEIGHT, v->sky_texture);

    // auto height
    float height = p[2];
    if ((int) height < 0) {
        height = (float) heightmap_value_at_const(&v->heightmap, (int) p[0], (int) p[1])->height + AUTO_HEIGHT_OVER_GROUND;
    }

    log_debug("--> starting render round");
    if (is_power_of_two(v->heightmap.width) && is_power_of_two(v->heightmap.height)) {
        render_terrain(p, height, sinphi, cosphi, horizon, distance, v, 1, dz);
    } else {
        render_terrain(p, height, sinphi, cosphi, horizon, distance, v, 0, dz);
    }
    log_debug("--> render round done!");
}
