/*
 * edge_light.h -- Edge's per-vertex point-light term, computed natively
 * (game/edge_inventory.cpp), shared by the in-job path and the native
 * submission builder (game/edge_submit.cpp).
 */
#pragma once
#include <cstdint>

struct EdgeLightIn {
    const uint8_t* verts;   /* the vertex records, big-endian, as the game stores them */
    uint32_t stride;        /* bytes per record */
    uint32_t nv;            /* records */
    float scale[3], offset[3];   /* position = int16 * scale + offset */
    float M[3][4];          /* object-to-world, rows (used when world) */
    bool world;
    uint32_t light_ea;      /* guest EA of the light list (32-byte records), 0 = none */
    uint32_t light_n;
};

/* Computes the term into out (nv * 4 bytes). False if no vertex is lit. */
bool hdfury_edge_light(const EdgeLightIn& in, uint8_t* out);

/* Space for n bytes of term in the RSX-visible ring: the guest EA (0 if
 * none) and, in *io, its RSX IO offset. */
uint32_t hdfury_edge_term_alloc(uint32_t n, uint32_t* io);

/* Native submission, verify mode: the in-job path reports what it wrote into
 * the hole at <hole> (n command words, and the term bytes if any). */
void hdfury_edge_submit_check(uint32_t hole, const uint32_t* w, unsigned n, const uint8_t* term, uint32_t term_bytes);
