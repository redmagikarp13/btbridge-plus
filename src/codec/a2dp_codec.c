// SPDX-License-Identifier: GPL-3.0-only
// The part of the codec contract that is not codec-specific: the identity matcher every vtable
// shares. It lives here, in a translation unit that includes no adapter and links no encoder,
// so the link can call it before any adapter is in the picture (plan D-9c). LDAC's own adapter
// is src/codec/a2dp_codec_ldac.c.

#include "a2dp_codec.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>

#include "avdtp.h"

// Identity only (plan D-6): the display name and avdtp.c's a2dp_codec_name() stay out of the
// decision, so a rename in the diagnostic helper cannot change which endpoint is picked.
// `vt` is whichever vtable is being asked, which is what lets an adapter write
// .matches = a2dp_codec_match_ids instead of binding its own address in a shim (D-9a).
bool a2dp_codec_match_ids(const a2dp_codec_vtable *vt, const a2dp_codec_caps *c) {
    if (!vt || !c) return false;
    if (c->codec_type != vt->codec_type) return false;
    // SBC and AAC are identified by the media codec type alone; avdtp.c:253 only fills the
    // vendor fields for a vendor codec, so comparing them there would be meaningless.
    if (vt->codec_type != A2DP_CODEC_VENDOR) return true; // avdtp.h:44
    return c->vendor_id == vt->vendor_id && c->vendor_codec_id == vt->vendor_codec_id;
}

int a2dp_codec_identity_key(uint8_t codec_type, uint32_t vendor_id, uint16_t vendor_codec_id,
                            char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    int n = (codec_type == A2DP_CODEC_VENDOR)
                ? snprintf(out, cap, "v:%08" PRIx32 ":%04x", vendor_id, (unsigned)vendor_codec_id)
                : snprintf(out, cap, "t:%02x", (unsigned)codec_type);
    if (n <= 0 || (size_t)n >= cap) {
        out[0] = '\0';
        return 0;
    }
    return 1;
}

static const a2dp_codec_vtable *g_registry[A2DP_CODEC_REGISTRY_MAX];
static size_t g_registry_count;

static int normalize_name_char(unsigned char c) {
    if (c == '-' || c == '_') return ' ';
    return tolower(c);
}

static bool codec_names_equal(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (normalize_name_char((unsigned char)*a) != normalize_name_char((unsigned char)*b)) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

// Vendor identity is the endpoint tuple plus the display name: two distinct adapters may share
// one tuple as long as their names differ. An adapter that carries no name falls back to the
// tuple alone, so anonymous duplicates of the same endpoint stay refused.
static bool same_codec_identity(const a2dp_codec_vtable *a, const a2dp_codec_vtable *b) {
    if (a->codec_type != b->codec_type) return false;
    if (a->codec_type != A2DP_CODEC_VENDOR) return true;
    if (a->vendor_id != b->vendor_id || a->vendor_codec_id != b->vendor_codec_id) return false;
    const bool named = a->name && a->name[0] && b->name && b->name[0];
    if (!named) return true;
    return codec_names_equal(a->name, b->name);
}

bool a2dp_codec_register(const a2dp_codec_vtable *codec) {
    if (!codec || !codec->matches) return false;
    for (size_t i = 0; i < g_registry_count; i++) {
        if (g_registry[i] == codec) return true;
        if (same_codec_identity(g_registry[i], codec)) return false;
    }
    if (g_registry_count >= A2DP_CODEC_REGISTRY_MAX) return false;
    g_registry[g_registry_count++] = codec;
    return true;
}

void a2dp_codec_registry_reset(void) {
    for (size_t i = 0; i < A2DP_CODEC_REGISTRY_MAX; i++) g_registry[i] = NULL;
    g_registry_count = 0;
}

size_t a2dp_codec_registered_count(void) { return g_registry_count; }

const a2dp_codec_vtable *a2dp_codec_registered_at(size_t index) {
    if (index >= g_registry_count) return NULL;
    return g_registry[index];
}

const a2dp_codec_vtable *a2dp_codec_find_caps(const a2dp_codec_caps *caps) {
    if (!caps) return NULL;
    for (size_t i = 0; i < g_registry_count; i++) {
        const a2dp_codec_vtable *vt = g_registry[i];
        if (vt && vt->matches && vt->matches(vt, caps)) return vt;
    }
    return NULL;
}

const a2dp_codec_vtable *a2dp_codec_find_by_name(const char *name) {
    if (!name || !name[0]) return NULL;
    for (size_t i = 0; i < g_registry_count; i++) {
        const a2dp_codec_vtable *vt = g_registry[i];
        if (vt && vt->name && vt->name[0] && codec_names_equal(vt->name, name)) return vt;
    }
    return NULL;
}

const char *a2dp_codec_display_name(const a2dp_codec_caps *caps) {
    if (!caps) return "other";
    const a2dp_codec_vtable *vt = a2dp_codec_find_caps(caps);
    if (vt && vt->name && vt->name[0]) return vt->name;
    return a2dp_codec_name(caps);
}
