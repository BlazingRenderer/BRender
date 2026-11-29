/*
 * rendertest - render the scene fixtures and check them against a stored
 * reference.
 *
 * One device per invocation. The device is fixed before the demo loop starts,
 * so a run covers every scene under that one device; run it again with a
 * different --device to cover another.
 *
 * The checksums are the same FNV-1a the gltfview benchmark reports. A hardware
 * context is read back from the colour buffer's offscreen texture, the software
 * path from the colour buffer itself; the scene setup mirrors gltfview's so
 * that the two agree pixel for pixel.
 */
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>
#include <brender.h>
#include <brddi.h>
#include <brglrend.h>
#include <brglrend1x.h>
#include <brsdl3dev.h>
#include <brvkrend.h>

#if defined(_MSC_VER) || defined(__MINGW32__)
#include <malloc.h> /* alloca() */
#else
#include <alloca.h>
#endif

#include <brcapture.h>
#include <parg.h>
#include "rt_demo.h"
#include "vkwitness.h"
#include "b2dwitness.h"
#include "bumpwitness.h"
#include "mipwitness.h"
#include "mswitness.h"
#include "pmwitness.h"
#include "parallaxwitness.h"
#include "materialwitness.h"
#include "tangentwitness.h"
#include "tangentdatawitness.h"
#include "wfwitness.h"

/* ------------------------------------------------------------------ */
/* GL entry points; SDL hands us the addresses, we don't use glad.    */
/*                                                                    */
/* glGetString stays here rather than in brcapture: the driver        */
/* token below is this harness's, not the checksum's.                 */
/* ------------------------------------------------------------------ */

typedef const unsigned char *(*rt_pfn_GetString)(unsigned int);

#define RT_GL_RENDERER 0x1F01u

/* ------------------------------------------------------------------ */
/* Configuration and results.                                         */
/* ------------------------------------------------------------------ */

/*
 * RT_MAX_SCENES is the most fixtures one run holds: the default set plus any
 * named on the command line. RT_MAX_ENTRIES is the size of the reference table
 * a run loads, which bounds a bless as well as a comparison. A run that needs
 * more of either fails rather than dropping what does not fit.
 *
 * The key names the device, the driver, the floating-point class, the pixel
 * type, the depth mode and the fixture, so a configuration costs one entry per
 * fixture in each class. 512 could not take the blessing round that added the
 * depth mode and the RGB software types; 4096 could not take the round that
 * gave the GL devices the same colour-type axis as softrend, which keys a
 * fixture once per type on each device. 8192 holds every configuration the
 * harness can key across 128 fixtures in both classes, with room for the
 * fixture set to grow. One file is what --reference, --bless and the merge in
 * rt_write_reference() are written against.
 *
 * RT_MAX_SCENES is the same problem one step out: 64 left no room for the
 * fixture set to grow. 256 is the room the cap was raised to.
 *
 * RT_MAX_KEY bounds a reference key and the rt_expect that holds one. A key
 * that would not fit is refused rather than truncated.
 */
#define RT_MAX_SCENES 256

/*
 * The frame every stored entry was rendered at. --width and --height are the
 * demo parser's options; rendertest overrides them, because a reference key
 * names its size and there is only one.
 */
#define RT_WIDTH       320
#define RT_HEIGHT      240
#define RT_MAX_ENTRIES 8192
#define RT_MAX_KEY     192
#define RT_MAX_LINE    1024

/*
 * The floating-point evaluation class of this build.
 *
 * Both classes implement IEEE-754; what differs is the width float and double
 * expressions are evaluated at. i686, and MSVC's 32-bit x87, keep them in
 * 80-bit x87 registers and round only on a store (FLT_EVAL_METHOD 2); x86-64,
 * aarch64 and a 32-bit build with -mfpmath=sse evaluate each operation at the
 * width its type declares (FLT_EVAL_METHOD 0). The two round differently, and
 * the difference reaches the frame through softrend's setup and through core's
 * scene setup, so the software rasteriser and glrend alike produce different
 * pixels from the same scene - a key has to say which class produced the
 * entry.
 *
 * MSVC defines no __FLT_EVAL_METHOD__ before C11; _M_IX86_FP is 0 when x87 is
 * in use rather than SSE.
 */
#if (defined(__FLT_EVAL_METHOD__) && __FLT_EVAL_METHOD__ == 2) || (defined(_M_IX86_FP) && _M_IX86_FP == 0)
#define RT_FP_CLASS "x87"
#else
#define RT_FP_CLASS "declared"
#endif

/*
 * Filled in by main(), through rt_parse_args() below, before the run starts.
 * The frame size is not here: every stored entry is RT_WIDTHxRT_HEIGHT and the
 * keys name their size, so there is only one.
 */
static const char *rt_cfg_device               = "glrend";
static br_uint_8   rt_cfg_pm_type              = BR_PMT_MAX; /* BR_PMT_MAX: none asked for */
static int         rt_cfg_bpp_set              = 0;
static int         rt_cfg_vulkan               = 0;
static int         rt_cfg_no_depth             = 0;
static int         rt_cfg_warmup               = 2;
static int         rt_cfg_bless                = 0;
static int         rt_cfg_env_witness          = 0;
static int         rt_cfg_mip_witness          = 0;
static int         rt_cfg_ms_witness           = 0;
static int         rt_cfg_2d_witness           = 0;
static int         rt_cfg_pm_witness           = 0;
static int         rt_cfg_parallax_witness     = 0;
static int         rt_cfg_bump_witness         = 0;
static int         rt_cfg_tangent_witness      = 0;
static int         rt_cfg_tangent_data_witness = 0;
static int         rt_cfg_material_witness     = 0;
static int         rt_cfg_wf_witness           = 0;
static int         rt_env_witness_done         = 0;
static int         rt_cfg_vk_witness           = 0;
static int         rt_vk_witness_done          = 0;
static const char *rt_cfg_reference            = RT_REFERENCE_DEFAULT;
static const char *rt_cfg_ref_driver           = NULL; /* reference driver token; NULL: this binary's own */
static const char *rt_cfg_scene_dir            = RT_SCENE_DIR_DEFAULT;
static char        rt_cfg_ppm_dir[512]         = "";
static const char *rt_cfg_scenes[RT_MAX_SCENES];
static int         rt_cfg_nscenes = 0;

/*
 * --list and --list-scene-dir are answered after BrDemoParseArgs() returns:
 * each is a question about the fixture set rather than a run, and a callback
 * has no way to end the parse successfully. Whichever comes first on the
 * command line wins, as it did when main() read them in order.
 */
static int         rt_cfg_list     = 0;
static const char *rt_cfg_list_dir = NULL;

typedef struct rt_scene {
    char name[64];
    char path[512];
} rt_scene;

typedef struct rt_result {
    char       scene[64];
    br_uint_64 hash;
    br_uint_32 coverage;
    br_uint_32 total;
} rt_result;

typedef struct rt_expect {
    char       key[RT_MAX_KEY];
    br_uint_64 hash;
} rt_expect;

typedef struct rt_state {
    /* Fixed before the demo runs. */
    const char *device;
    br_uint_8   pm_type;
    int         width;
    int         height;
    int         warmup;
    int         no_depth;
    int         bless;

    char reference[512];
    char ppm_dir[512];          /* empty: don't export */
    char driver[128];           /* short driver token, e.g. "llvmpipe" */
    char reference_driver[128]; /* empty: look up under driver above */

    rt_scene *scenes;
    int       nscenes;
    int       scene_index;

    /* Per-scene. */
    br_actor *scene_root;
    int       frame_index;

    /*
     * Grey shade ramp used only by the software PPM export. Built per scene
     * from the materials' index_base/index_range; NULL on the hardware path.
     */
    br_pixelmap *shade_palette;

    /* Output. */
    rt_result *results;
    int        nresults;
    int        compared;    /* results scored against a stored entry, not NO-REFERENCE */
    int        noreference; /* results with no stored entry to score against at all    */

    rt_expect *expects;
    int        nexpects;

    SDL_Window      *window;
    br_capture_gl    gl;
    rt_pfn_GetString GetString;

    int env_ok;
    int failures;
} rt_state;

static int g_failed;

/* ------------------------------------------------------------------ */
/* Checksum: identical to gltfview's benchmark.                       */
/* ------------------------------------------------------------------ */

static void rt_checksum_gl(rt_state *st, rt_demo *demo, br_uint_64 *out_hash, br_uint_32 *out_covered, br_uint_32 *out_total)
{
    int        w = 0, h = 0;
    br_uint_8 *px;
    br_uint_64 hash    = 1469598103934665603ull;
    br_uint_32 covered = 0;

    SDL_GetWindowSizeInPixels(st->window, &w, &h);

    if(w <= 0 || h <= 0) {
        *out_hash    = hash;
        *out_covered = *out_total = 0;
        return;
    }

    px = BrResAllocate(NULL, (br_size_t)w * h * 4, BR_MEMORY_APPLICATION);

    if(!BrCaptureReadbackGL(&st->gl, demo->colour_buffer, w, h, px)) {
        BrResFree(px);
        *out_hash    = hash;
        *out_covered = *out_total = 0;
        return;
    }

    for(br_uint_32 i = 0; i < (br_uint_32)w * (br_uint_32)h; ++i) {
        const br_uint_8 *p = px + (br_size_t)i * 4;

        for(int c = 0; c < 4; ++c) {
            hash ^= p[c];
            hash *= 1099511628211ull;
        }

        if(p[0] || p[1] || p[2])
            ++covered;
    }

    BrResFree(px);

    *out_hash    = hash;
    *out_covered = covered;
    *out_total   = (br_uint_32)w * (br_uint_32)h;
}

static void rt_checksum_software(rt_state *st, rt_demo *demo, br_uint_64 *out_hash, br_uint_32 *out_covered, br_uint_32 *out_total)
{
    br_pixelmap *pm      = demo->colour_buffer;
    br_pixelmap *pal     = NULL;
    br_uint_64   hash    = 1469598103934665603ull;
    br_uint_32   covered = 0;

    if(pm == NULL || pm->pixels == NULL || pm->width == 0 || pm->height == 0 || BrPixelmapPixelSize(pm) == 0) {
        *out_hash    = hash;
        *out_covered = *out_total = 0;
        return;
    }

    hash = BrCaptureHashPixelmap(hash, pm, &covered);

    if((pal = pm->map) != NULL && pal->pixels != NULL && pal->width != 0 && pal->height != 0 && BrPixelmapPixelSize(pal) != 0)
        hash = BrCaptureHashPixelmap(hash, pal, NULL);

    *out_hash    = hash;
    *out_covered = covered;
    *out_total   = (br_uint_32)pm->width * (br_uint_32)pm->height;
}

/* ------------------------------------------------------------------ */
/* Scene construction.                                                */
/* ------------------------------------------------------------------ */

static br_actor *rt_find_camera(br_actor *a)
{
    if(a->type == BR_ACTOR_CAMERA)
        return a;

    for(br_actor *c = a->children; c != NULL; c = c->next) {
        br_actor *r = rt_find_camera(c);

        if(r != NULL)
            return r;
    }

    return NULL;
}

/*
 * A material's lookup tables (index_shade/index_blend/index_fog/screendoor) are
 * BR_PMT_INDEX_8 pixelmaps with no palette: their pixels are indices into the
 * table itself, not colours. There is no palette to requantise through and the
 * rasterisers read the table's bytes directly, so they must be left untouched.
 */
static br_boolean rt_is_lookup_table(const br_pixelmap *pm)
{
    return pm->type == BR_PMT_INDEX_8 && pm->map == NULL;
}

/*
 * Build an optimal CLUT for every pixelmap in the scene; gltfview does this.
 *
 * The loader leaves a NULL entry for an image it could not obtain - a file the
 * URI names but that is not there, or that it cannot read; an image that is
 * present but broken refuses the load instead - so a table it filled can have
 * holes in it.
 */
static br_pixelmap *rt_build_clut(br_pixelmap *const *maps, size_t nmaps)
{
    br_pixelmap *clut;

    clut = BrPixelmapAllocate(BR_PMT_RGBX_888, 1, 256, NULL, BR_PMAF_NORMAL);
    BrPixelmapPixelSet(clut, 0, 0, 0);

    BrQuantBegin();
    for(size_t i = 0; i < nmaps; ++i) {
        br_pixelmap *pm = maps[i];

        if(pm == NULL || rt_is_lookup_table(pm))
            continue;

        for(int y = 0; y < pm->height; y++) {
            for(int x = 0; x < pm->width; x++) {
                br_colour col = BrPixelmapPixelGet(pm, -pm->origin_x + x, -pm->origin_y + y);

                br_uint_8 rgb[3] = {
                    [0] = BR_RED(col),
                    [1] = BR_GRN(col),
                    [2] = BR_BLU(col),
                };

                BrQuantAddColours(rgb, 1);
            }
        }
    }

    BrQuantMakePalette(1, 255, clut);
    BrQuantEnd();

    return clut;
}

/*
 * Build the grey ramp the software PPM export applies to an INDEX_8 frame.
 *
 * The software indexed path does not store colours: softrend's indexed
 * lighting (drivers/softrend/light8.c) scales the surface intensity into
 * [index_base, index_base + index_range] and the rasteriser writes that shade
 * index straight into the colour buffer. The index is only meaningful through
 * a palette that maps the band to a ramp, and an untextured scene leaves the
 * CLUT built above completely empty (rt_build_clut() only sees pixelmaps).
 *
 * Read index_base/index_range from the materials, the same fields the indexed
 * lighting path consumes, and lay a linear grey ramp across the band they
 * cover. This makes the frame readable as a grey shape - a bpp8 software
 * export is a SHAPE only, hue is lost, so it is not colour-comparable with
 * bpp15/16/24. This is deliberately not a real CLUT: a faithful colour export
 * needs a palette built from the scene's textures/materials and a re-bless of
 * the reference.
 */
static br_pixelmap *rt_build_shade_palette(br_material *const *mats, size_t nmats)
{
    br_pixelmap *pal;
    int          base = 256, top = -1;

    for(size_t i = 0; i < nmats; ++i) {
        int b = mats[i]->index_base;
        int r = mats[i]->index_range;

        if(b < 0)
            b = 0;

        if(r <= 0)
            continue;

        if(b < base)
            base = b;

        if(b + r > top)
            top = b + r;
    }

    /*
     * No usable material range (or materials absent): fall back to the whole
     * index space so the shape is still visible.
     */
    if(top <= base) {
        base = 0;
        top  = 255;
    }

    if((pal = BrPixelmapAllocate(BR_PMT_RGBX_888, 1, 256, NULL, BR_PMAF_NORMAL)) == NULL)
        return NULL;

    for(int i = 0; i < 256; ++i) {
        br_uint_8 grey;

        if(i < base)
            grey = 0;
        else if(i >= top)
            grey = 255;
        else
            grey = (br_uint_8)(255 * (i - base + 1) / (top - base + 1));

        BrPixelmapPixelSet(pal, 0, i, BR_COLOUR_RGB(grey, grey, grey));
    }

    return pal;
}

static br_error rt_load_scene(rt_state *st, rt_demo *demo, int index)
{
    const rt_scene *s = &st->scenes[index];
    br_fmt_results *results;
    br_actor       *root;

    br_gltf_options opts = {
        .pm_type = demo->colour_buffer->type,
    };

    if(demo->hw_accel) {
        opts.pm_type = BR_PMT_RGBA_8888;
    } else {
        switch(demo->colour_buffer->type) {
            case BR_PMT_INDEX_8:
                opts.pm_type = BR_PMT_RGBA_8888;
                break;
            case BR_PMT_RGB_565:
            case BR_PMT_RGB_555:
                opts.pm_type = BR_PMT_INDEX_8;
                break;
            default:
                break;
        }
    }

    if((results = BrFmtGLTFActorLoadMany(s->path, &opts)) == NULL || results->nactors == 0) {
        BrLogError("RT", "Failed to load %s", s->path);
        return BRE_FAIL;
    }

    if((root = BrActorAllocate(BR_ACTOR_NONE, NULL)) == NULL) {
        BrLogError("RT", "Failed to allocate scene root");
        return BRE_FAIL;
    }

    root->identifier = BrResStrDup(root, s->name);
    BrActorAdd(demo->world, root);
    st->scene_root = root;

    for(br_size_t i = 0; i < results->nactors; ++i)
        BrActorAdd(root, results->actors[i]);

    br_pixelmap *clut = rt_build_clut(results->pixelmaps, results->npixelmaps);
    BrPixelmapPaletteSet(demo->colour_buffer, clut);

    if(!demo->hw_accel && demo->colour_buffer->type == BR_PMT_INDEX_8)
        st->shade_palette = rt_build_shade_palette(results->materials, results->nmaterials);

    for(size_t i = 0; i < results->npixelmaps; ++i) {
        br_pixelmap *pm = results->pixelmaps[i];

        if(pm == NULL)
            continue;

        if(demo->colour_buffer->type == BR_PMT_INDEX_8 && !rt_is_lookup_table(pm)) {
            const br_pixelmap_convert_options cvtopts = {
                .index_alpha_threshold = 0,
                .target_clut           = clut,
            };
            br_pixelmap *tmp = BrPixelmapConvert(pm, BR_PMT_INDEX_8, &cvtopts);

            pm->type      = BR_PMT_INDEX_8;
            pm->row_bytes = tmp->row_bytes;

            BrResFree(pm->pixels);
            pm->pixels = BrResAdd(pm, BrResRemove(tmp->pixels));

            if(pm->map != NULL)
                BrResFree(pm->map);

            pm->map = clut;

            BrPixelmapFree(tmp);
        } else {
            if(pm->map != NULL)
                BrTableUpdate(pm->map, BR_TABU_ALL);
        }

        BrMapUpdate(pm, BR_MAPU_ALL);
    }

    for(br_size_t i = 0; i < results->nmaterials; ++i)
        BrMaterialUpdate(results->materials[i], BR_MATU_ALL);

    for(br_size_t i = 0; i < results->nmodels; ++i) {
        if(results->models[i] != NULL)
            BrModelUpdate(results->models[i], BR_MODU_ALL);
    }

    demo->camera = rt_find_camera(root);

    if(demo->camera == NULL) {
        BrLogError("RT", "%s has no camera", s->name);
        return BRE_FAIL;
    }

    /*
     * The order table's depth bounds come from the camera; without them it
     * divides by a zero z range. The aspect has to be set per scene rather
     * than left to BrDemoDefaultOnResize(), which runs once and so only ever
     * touches the first scene's camera.
     */
    {
        br_camera *cam = demo->camera->type_data;

        demo->order_table->min_z = cam->hither_z;
        demo->order_table->max_z = cam->yon_z;
        cam->aspect              = BR_DIV(BR_SCALAR(demo->colour_buffer->width), BR_SCALAR(demo->colour_buffer->height));
    }

    st->frame_index = 0;
    return BRE_OK;
}

static void rt_unload_scene(rt_state *st, rt_demo *demo)
{
    if(st->shade_palette != NULL) {
        BrPixelmapFree(st->shade_palette);
        st->shade_palette = NULL;
    }

    if(st->scene_root == NULL)
        return;

    BrActorRemove(st->scene_root);
    BrActorFree(st->scene_root);
    st->scene_root = NULL;
    demo->camera   = NULL;
}

/* ------------------------------------------------------------------ */
/* Reference file.                                                    */
/* ------------------------------------------------------------------ */

/*
 * The key names the driver that produced the frame and the floating-point
 * class it was built with, so a reference records a build fact and bit-
 * exactness across rasterisers stays visible. --reference-driver substitutes a
 * different token for lookup only, so a run can score against another
 * rasteriser's pixels without writing a second copy of the file; --bless still
 * records the driver that actually rendered.
 *
 * A key that does not fit the buffer is refused rather than truncated: a
 * shortened key names a different entry, or none at all, and the run would
 * score against that without ever saying so.
 */
static br_error rt_make_key(char *dst, size_t n, rt_state *st, const char *driver, const char *scene)
{
    const char *mode = st->no_depth ? "zs" : "zb";
    int         len  = snprintf(dst, n, "%s/%s/%s/%s/%u/%dx%d/%s", st->device, driver, RT_FP_CLASS, mode, (unsigned)st->pm_type, st->width,
                                st->height, scene);

    if(len < 0 || (size_t)len >= n) {
        BrLogError("RT",
                   "reference key `%s/%s/%s/%s/%u/%dx%d/%s' is %d characters, more than the %zu this harness holds; the key is not "
                   "truncated to fit",
                   st->device, driver, RT_FP_CLASS, mode, (unsigned)st->pm_type, st->width, st->height, scene, len, n);
        return BRE_FAIL;
    }

    return BRE_OK;
}

/* The driver token the reference is looked up under. */
static const char *rt_lookup_driver(rt_state *st)
{
    return st->reference_driver[0] != '\0' ? st->reference_driver : st->driver;
}

/*
 * Load the reference table.
 *
 * A line that is not "<key> <hash>" names no entry, and an entry that is
 * missing is scored as NO-REFERENCE - which is not a failure, so a reference
 * file that half-parsed is a run that reports PASS with nothing behind it. A
 * key longer than this harness holds is the same defect from the other side:
 * shortened, it names a different entry.
 *
 * A file that will not open, or a read that stops on anything other than
 * end-of-file (fopen() succeeds on a directory, fgets() then fails with
 * EISDIR), is the same defect again: every fixture is scored NO-REFERENCE and
 * the run passes. --bless is the one run that may have nothing to read.
 */
static br_error rt_load_reference(rt_state *st)
{
    FILE *fp = fopen(st->reference, "r");
    char  line[RT_MAX_LINE];
    int   lineno = 0;

    if(fp == NULL) {
        if(st->bless && errno == ENOENT)
            return BRE_OK;

        BrLogError("RT", "Could not open reference `%s': %s; an absent reference is not a table with no entry for this key", st->reference,
                   strerror(errno));
        return BRE_FAIL;
    }

    while(fgets(line, sizeof(line), fp) != NULL) {
        char *p = line;
        char *nl;

        ++lineno;

        while(*p == ' ' || *p == '\t')
            ++p;

        if(*p == '#' || *p == '\n' || *p == '\r' || *p == '\0')
            continue;

        /*
         * Refuse rather than drop. An entry that does not fit is a reference
         * the run would score against as if it had never been written.
         */
        if(st->nexpects >= RT_MAX_ENTRIES) {
            BrLogError("RT", "%s holds more than RT_MAX_ENTRIES (%d) entries; raise it rather than score against a short table",
                       st->reference, RT_MAX_ENTRIES);
            fclose(fp);
            return BRE_FAIL;
        }

        {
            rt_expect *e  = &st->expects[st->nexpects];
            char      *sp = strchr(p, ' ');
            char      *end;

            if((nl = strchr(p, '\n')) != NULL)
                *nl = '\0';

            if((nl = strchr(p, '\r')) != NULL)
                *nl = '\0';

            /* "<key> <hash>" */
            if(sp == NULL || sp == p || sp[1] == '\0') {
                BrLogError("RT", "%s:%d: not `<key> <hash>': a reference that does not parse is scored as if the entry were absent",
                           st->reference, lineno);
                fclose(fp);
                return BRE_FAIL;
            }

            *sp = '\0';

            if(strlen(p) >= sizeof(e->key)) {
                BrLogError("RT", "%s:%d: key is %zu characters, more than the %zu this harness holds; it is not truncated to fit",
                           st->reference, lineno, strlen(p), sizeof(e->key));
                fclose(fp);
                return BRE_FAIL;
            }

            e->hash = strtoull(sp + 1, &end, 16);

            while(*end == ' ' || *end == '\t')
                ++end;

            if(end == sp + 1 || *end != '\0') {
                BrLogError("RT", "%s:%d: `%s' is not a hexadecimal checksum", st->reference, lineno, sp + 1);
                fclose(fp);
                return BRE_FAIL;
            }

            snprintf(e->key, sizeof(e->key), "%s", p);
            ++st->nexpects;
        }
    }

    /*
     * fgets() returns NULL on error as well as at end-of-file, and errno holds
     * the read error; take it before fclose() can overwrite it.
     */
    if(ferror(fp)) {
        int err = errno;

        BrLogError("RT", "Could not read reference `%s': %s; a reference that failed to read is not a table with no entry for this key",
                   st->reference, strerror(err));
        fclose(fp);
        return BRE_FAIL;
    }

    fclose(fp);

    return BRE_OK;
}

static rt_expect *rt_find_expect(rt_state *st, const char *key)
{
    for(int i = 0; i < st->nexpects; ++i) {
        if(strcmp(st->expects[i].key, key) == 0)
            return &st->expects[i];
    }

    return NULL;
}

/*
 * Merge this run's results into the reference so blessing one environment does
 * not drop another's entries.
 *
 * A bless that would not fit, or a result whose key does not fit, is refused
 * outright rather than writing the entries that do: a reference that quietly
 * lost an entry is a run that quietly stopped checking it.
 *
 * A bless that cannot open the file for writing is a failed run, not a logged
 * note: the reference on disk would not be the one the next run scores against.
 */
/*
 * Entries are written in key order. The order they were loaded or blessed in
 * is otherwise not visible, and without this one changed entry rewrites the
 * whole file's order and buries the change in the diff.
 */
static int rt_expect_compare(const void *a, const void *b)
{
    return strcmp(((const rt_expect *)a)->key, ((const rt_expect *)b)->key);
}

static void rt_write_reference(rt_state *st)
{
    FILE *fp;
    int   wanted = st->nexpects;

    for(int i = 0; i < st->nresults; ++i) {
        char key[RT_MAX_KEY];

        if(rt_make_key(key, sizeof(key), st, st->driver, st->results[i].scene) != BRE_OK) {
            ++st->failures;
            return;
        }

        if(rt_find_expect(st, key) == NULL)
            ++wanted;
    }

    if(wanted > RT_MAX_ENTRIES) {
        BrLogError("RT", "%s would need %d entries, more than the %d this harness holds; raise RT_MAX_ENTRIES", st->reference, wanted,
                   RT_MAX_ENTRIES);
        ++st->failures;
        return;
    }

    for(int i = 0; i < st->nresults; ++i) {
        char       key[RT_MAX_KEY];
        rt_expect *e;

        if(rt_make_key(key, sizeof(key), st, st->driver, st->results[i].scene) != BRE_OK) {
            ++st->failures;
            return;
        }

        e = rt_find_expect(st, key);

        if(e != NULL) {
            e->hash = st->results[i].hash;
        } else {
            e = &st->expects[st->nexpects++];
            snprintf(e->key, sizeof(e->key), "%s", key);
            e->hash = st->results[i].hash;
        }
    }

    if((fp = fopen(st->reference, "w")) == NULL) {
        BrLogError("RT", "Could not write %s: %s", st->reference, strerror(errno));
        ++st->failures;
        return;
    }

    fprintf(fp, "# rendertest reference\n");
    fprintf(fp, "# key=<device>/<driver>/<fp-class>/<zb|zs>/<pixel-type>/<WxH>/<scene> value=checksum\n");

    qsort(st->expects, st->nexpects, sizeof(st->expects[0]), rt_expect_compare);

    for(int i = 0; i < st->nexpects; ++i)
        fprintf(fp, "%s %016llx\n", st->expects[i].key, (unsigned long long)st->expects[i].hash);

    fclose(fp);
    printf("RT reference=%s written (%d entries)\n", st->reference, st->nexpects);
}

/* ------------------------------------------------------------------ */
/* Per-scene completion.                                              */
/* ------------------------------------------------------------------ */

/*
 * Dump the frame as a PPM. The software path hands the facade its colour
 * buffer directly and lets it normalise whatever pixel type that is; the GL
 * path has to build one, because the frame lives in the framebuffer.
 */
static void rt_export_ppm(rt_state *st, rt_demo *demo)
{
    char path[600];

    if(st->ppm_dir[0] == '\0')
        return;

    snprintf(path, sizeof(path), "%s/%s.ppm", st->ppm_dir, st->scenes[st->scene_index].name);

    if(!demo->hw_accel) {
        br_pixelmap *save = demo->colour_buffer->map;

        /*
         * The software INDEX_8 colour buffer is a buffer of shade indices, not
         * colours (see rt_build_shade_palette()); BrFmtImageSave() only exports
         * it by applying a palette. Lend it the grey ramp for the length of the
         * save and put the colour buffer back exactly as it was: the checksum
         * has already been taken from the un-paletted buffer and the next scene
         * must not render against this diagnostic palette.
         */
        if(save == NULL && st->shade_palette != NULL)
            demo->colour_buffer->map = st->shade_palette;

        BrFmtImageSave(path, demo->colour_buffer, BR_FMT_IMAGE_PPM);

        demo->colour_buffer->map = save;
        return;
    }

    {
        int        w = 0, h = 0;
        br_uint_8 *px;

        SDL_GetWindowSizeInPixels(st->window, &w, &h);

        if(w <= 0 || h <= 0)
            return;

        if((px = BrResAllocate(NULL, (br_size_t)w * h * 4, BR_MEMORY_APPLICATION)) == NULL)
            return;

        if(BrCaptureReadbackGL(&st->gl, demo->colour_buffer, w, h, px))
            BrCaptureExportPPM(path, px, w, h);

        BrResFree(px);
    }
}

static void rt_finish_scene(rt_state *st, rt_demo *demo)
{
    br_uint_64  hash    = 0;
    br_uint_32  covered = 0, total = 0;
    char        key[RT_MAX_KEY];
    rt_expect  *e;
    const char *status;

    if(demo->hw_accel)
        rt_checksum_gl(st, demo, &hash, &covered, &total);
    else
        rt_checksum_software(st, demo, &hash, &covered, &total);

    rt_export_ppm(st, demo);

    /*
     * Cannot fire while the scene list fits in RT_MAX_SCENES, which main()
     * enforces; refuse rather than drop all the same, because a scene with no
     * result is a scene with no relation and no coverage check.
     */
    if(st->nresults >= RT_MAX_SCENES) {
        BrLogError("RT", "%s: more results than the %d this harness holds; raise RT_MAX_SCENES", st->scenes[st->scene_index].name, RT_MAX_SCENES);
        ++st->failures;
    } else {
        rt_result *r = &st->results[st->nresults++];

        snprintf(r->scene, sizeof(r->scene), "%s", st->scenes[st->scene_index].name);
        r->hash     = hash;
        r->coverage = covered;
        r->total    = total;
    }

    /*
     * A key that does not fit is a failed run, not a shortened key: the lookup
     * would name a different entry, or none, and score against that.
     */
    if(rt_make_key(key, sizeof(key), st, rt_lookup_driver(st), st->scenes[st->scene_index].name) != BRE_OK) {
        status = "BAD-KEY";
        ++st->failures;
    } else if(st->bless) {
        status = "BLESS";
    } else if(!st->env_ok) {
        status = "NO-REFERENCE";
        ++st->noreference;
    } else if((e = rt_find_expect(st, key)) == NULL) {
        status = "NO-REFERENCE";
        ++st->noreference;
    } else if(e->hash == hash) {
        status = "MATCH";
        ++st->compared;
    } else {
        status = "CHANGED";
        ++st->compared;
        ++st->failures;
    }

    printf("RT device=%s driver=%s mode=%s type=%u size=%dx%d scene=%s checksum=%016llx coverage=%.2f%% (%u/%u) %s\n", st->device,
           st->driver, st->no_depth ? "zs" : "zb", (unsigned)st->pm_type, st->width, st->height, st->scenes[st->scene_index].name,
           (unsigned long long)hash, total != 0 ? 100.0 * (double)covered / (double)total : 0.0, covered, total, status);
}

/* ------------------------------------------------------------------ */
/* Relations: cases that must differ from each other.                 */
/* ------------------------------------------------------------------ */

typedef struct rt_relation {
    const char *a;
    const char *b;
    br_boolean  equal; /* BR_TRUE: must match. BR_FALSE: must differ. */

    /*
     * Only check under this colour buffer type, or RT_ANY_TYPE for any. The
     * indexed lookup tables, the indexed fog and dithered_map are INDEX_8 only:
     * a shade table of the wrong type simply does not match an RGB block and no
     * RGB block declares a fog type at all, so the renderer drops both - which
     * is the behaviour, not a failure, and asserting the relation there would be
     * asserting something false.
     */
    br_uint_8 pm_type;

    /*
     * Only check in this depth mode, or RT_ANY_MODE. pentprim has no
     * z-sorted (no depth buffer) block that carries an indexed shade table, an
     * indexed blend table or a fog table at all, so in that mode those three
     * pieces of state are dropped and the relation would be asserting the
     * opposite of what the renderer does.
     */
    br_uint_8 mode;

    /*
     * Only check under this device, or NULL for any. glrend has no indexed
     * rasteriser and is always perspective correct, so the shading mode and the
     * affine/perspective distinction do not exist there: asserting either would
     * be asserting a softrend property of a hardware frame.
     */
    const char *device;
} rt_relation;

/*
 * A colour buffer type, or RT_ANY_TYPE for any; a depth mode, or RT_ANY_MODE
 * for either. Used by both the relation table and the blank table below.
 *
 * Both have to be spelled out on every entry. An unset .pm_type is 0, which is
 * BR_PMT_INDEX_1 - a type this harness never runs - and an unset .mode is 0,
 * which is RT_MODE_ZB, a real mode, so an entry that omits either is checked in
 * the configurations that field happens to select and skipped everywhere else,
 * without a word.
 */
#define RT_ANY_TYPE 0xff
#define RT_ANY_MODE 0xff
#define RT_MODE_ZB  0
#define RT_MODE_ZS  1

/*
 * An MMX-family relation. The MMX rasterisers only exist for the 555 and 565
 * outputs, so the same pair has to be asserted at both types - and neither of
 * the other two depths, where the family's flags have no block to select and
 * the frames agree for reasons that say nothing about the kernel.
 */
#define RT_MMX_NE(a_, b_)                                                                                       \
    {.a = a_, .b = b_, .equal = BR_FALSE, .pm_type = BR_PMT_RGB_555, .mode = RT_MODE_ZB, .device = "softrend"}, \
        {.a = a_, .b = b_, .equal = BR_FALSE, .pm_type = BR_PMT_RGB_565, .mode = RT_MODE_ZB, .device = "softrend"}

/*
 * A relation that holds only where the bound colour map is sampled. The
 * matcher's texture axis is the output format, so an INDEX_8 map with a palette
 * reaches the frame at 8, 15 and 16bpp and not at 888, where no block declares
 * an INDEX_8 texture. See the render-feature relation block for the measurement.
 */
#define RT_MAPPED_NE(a_, b_, mode_)                                                                            \
    {.a = a_, .b = b_, .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = mode_, .device = "softrend"},     \
        {.a = a_, .b = b_, .equal = BR_FALSE, .pm_type = BR_PMT_RGB_555, .mode = mode_, .device = "softrend"}, \
        {.a = a_, .b = b_, .equal = BR_FALSE, .pm_type = BR_PMT_RGB_565, .mode = mode_, .device = "softrend"}

/*
 * The lighting fixtures. Each pair differs by one property of one light -
 * whether it hits, how far it reaches, whether it is directional or
 * ambient-only - so a light path that stops applying one fails here rather
 * than only moving a checksum.
 *
 * The type is RT_ANY_TYPE and the mode RT_ANY_MODE, and both have to be spelled
 * out: an unset field is 0, which for the type is BR_PMT_INDEX_1 and for the
 * mode RT_MODE_ZB, so a relation that omits either is skipped rather than
 * checked. Neither the lighting nor the material is decided by the output type
 * or the depth mode.
 *
 * The columns are hand-aligned, so the table is held out of clang-format.
 */
// clang-format off
static const rt_relation rt_relations[] = {
    {.a = "scene-spot-hit",       .b = "scene-spot-miss",        .equal = BR_FALSE, .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE},
    {.a = "scene-radius-near",    .b = "scene-radius-far",       .equal = BR_FALSE, .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE},
    {.a = "scene-directional",    .b = "scene-directional-miss", .equal = BR_FALSE, .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE},
    {.a = "scene-directional",    .b = "scene-unlit",            .equal = BR_FALSE, .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE},
    {.a = "scene-colour",         .b = "scene-unlit",            .equal = BR_FALSE, .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE},
    {.a = "scene-colour",         .b = "scene-colour-two",       .equal = BR_FALSE, .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE},
    {.a = "scene-colour-ambient", .b = "scene-unlit",            .equal = BR_FALSE, .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE},
    {.a = "scene-specular",       .b = "scene-directional",      .equal = BR_FALSE, .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE},
    {.a = "scene-scale-spot",     .b = "scene-unlit",            .equal = BR_FALSE, .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE},
    /* The turn has to reach the light, or the fixture is back on-axis. */
    {.a = "scene-scale-spot",     .b = "scene-scale-spot-off",   .equal = BR_FALSE, .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE},
    /* The negative control: an unlit material ignores lights entirely. */
    {.a = "scene-unlit",          .b = "scene-unlit-plain",      .equal = BR_TRUE,  .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE},
    /* BR_LIGHT_VIEW selects no path, so the flag is a no-op on the same rig. */
    {.a = "scene-view-space",     .b = "scene-spot-hit",         .equal = BR_TRUE,  .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE},

    /*
     * The cutoff volume is the only difference between the volume scenes and
     * their control, and every device that honours it must show the difference:
     * softrend and glrend1x (which borrows softrend's T&L) always have, and
     * glrend does now that its driver carries the volume.
     *
     * softrend is scoped to the colour path: the indexed (8bpp) lighting path
     * has no volume support at all, here or in 1.3.2 - light8.c carries none of
     * light24.c's volume variants - so at INDEX_8 the three scenes are
     * deliberately identical. The GL devices have no bit-depth axis, so their
     * type is unconstrained.
     */
    {.a = "scene-light-volume",     .b = "scene-light-volume-off", .equal = BR_FALSE, .pm_type = BR_PMT_RGB_888, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-light-volume-cut", .b = "scene-light-volume-off", .equal = BR_FALSE, .pm_type = BR_PMT_RGB_888, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-light-volume",     .b = "scene-light-volume-off", .equal = BR_FALSE, .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE,
     .device = "glrend"},
    {.a = "scene-light-volume-cut", .b = "scene-light-volume-off", .equal = BR_FALSE, .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE,
     .device = "glrend"},
    {.a = "scene-light-volume",     .b = "scene-light-volume-off", .equal = BR_FALSE, .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE,
     .device = "glrend1x"},
    {.a = "scene-light-volume-cut", .b = "scene-light-volume-off", .equal = BR_FALSE, .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE,
     .device = "glrend1x"},

    /*
     * The render-feature fixtures. Each pair differs by one piece of material
     * state, so a path that silently stops firing fails here rather than only
     * moving a checksum - which for state the renderer ignores looks like a
     * perfectly good frame.
     *
     * scene-persp and scene-tex-arb are pinned to RT_MODE_ZB, and the pin is a
     * measurement rather than a default: in the Z-sort mode at 555 and 565 the
     * frames each names are identical to scene-textured's (measured at both
     * types), so the premise
     * each asserts - that the perspective flag and the arbitrary-UV flag reach
     * the rasteriser - is false in that mode. Waking either would fail for a
     * reason that has nothing to do with the renderer. Every other pair in the
     * block holds in both modes and is asserted at RT_ANY_MODE.
     */
    {.a = "scene-smooth",         .b = "scene-flat",             .equal = BR_FALSE, .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-textured-shade", .b = "scene-textured",         .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_MODE_ZB},
    /*
     * The perspective and arbitrary-UV flags, asserted where the bound map is
     * sampled. scene-textured binds an INDEX_8 map with a palette, and the
     * matcher's texture axis is the output format: the indexed kernels take that
     * map at 8bpp and the MMX family's textured rows require exactly it at 555
     * and 565, but no block at 888 declares an INDEX_8 texture - so at that type
     * the map is dropped and both frames are the same untextured cube. That is
     * measured in both rasterisers, and asserting either pair at 888 would be
     * asserting the opposite of what they do.
     */
    RT_MAPPED_NE("scene-persp", "scene-textured", RT_MODE_ZB),
    {.a = "scene-persp-shade",    .b = "scene-persp",            .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_MODE_ZB},
    RT_MAPPED_NE("scene-tex-arb", "scene-textured", RT_MODE_ZB),
    /*
     * The 32x32 map in the Z-sort mode: the mode is where pentprim's
     * TriangleRender_PT_I8_32 packs the base texel from the wrong width, and
     * scene-persp is the same rig one map size away, so a fixture that quietly
     * kept a 64 map fails here by name rather than by moving a checksum. The
     * z-buffered pair is the same shape through TriangleRender_ZPT_I8_D16_32,
     * which never had the slip; this relation is checked in the mode that did.
     */
    {.a = "scene-tex-32",         .b = "scene-persp",            .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_MODE_ZS,
     .device = "softrend"},
    {.a = "scene-shade",          .b = "scene-smooth",           .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_MODE_ZB},
    {.a = "scene-decal",          .b = "scene-textured-shade",   .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_ANY_MODE},
    {.a = "scene-fog",            .b = "scene-smooth",           .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_MODE_ZB},
    {.a = "scene-blend",          .b = "scene-blend-off",        .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_MODE_ZB},
    {.a = "scene-dither",         .b = "scene-persp",            .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_ANY_MODE},

    /*
     * The mip pair: glrend samples a chain, so the frames differ; glrend1x maps only
     * BRT_FILTER, and softrend samples per fragment but never a level, so on both the flag is
     * invisible and the frames must match. That is the reach of the feature, which the witness
     * cannot state - it refuses every device but glrend.
     */
    {.a = "scene-mip",            .b = "scene-mip-off",          .equal = BR_FALSE, .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE,
     .device = "glrend"},
    {.a = "scene-mip",            .b = "scene-mip-off",          .equal = BR_TRUE,  .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE,
     .device = "glrend1x"},
    {.a = "scene-mip",            .b = "scene-mip-off",          .equal = BR_TRUE,  .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE,
     .device = "softrend"},

    /*
     * The RGB-output shade-table witness. The shape is reached at the 555/565
     * paths in both depth modes: the z-sorted cells from prm_t15/prm_t16 and the
     * z-buffered ones from soft_t15/soft_t16 (which list the general rows before
     * the MMX table so its untextured rows do not take the state). An 888 output
     * has no MMX table and reaches its own cell either way.
     * scene-textured-shade is the control for the smooth pair (the same rig with
     * an INDEX_8 table, which at these types matches no shaded block and draws
     * the untextured one instead); scene-flat is the control for the flat pair,
     * whose constant-intensity cousin it is.
     */
    {.a = "scene-shade-rgb555",      .b = "scene-textured-shade", .equal = BR_FALSE, .pm_type = BR_PMT_RGB_555, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-shade-rgb565",      .b = "scene-textured-shade", .equal = BR_FALSE, .pm_type = BR_PMT_RGB_565, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-shade-rgb555-flat", .b = "scene-flat",           .equal = BR_FALSE, .pm_type = BR_PMT_RGB_555, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-shade-rgb565-flat", .b = "scene-flat",           .equal = BR_FALSE, .pm_type = BR_PMT_RGB_565, .mode = RT_ANY_MODE,
     .device = "softrend"},

    /*
     * The exact 256x256 shade-table cell. The blend twin is the control: if the
     * z-buffered 256x256 row stops being selected, the primitive falls through
     * to the arbitrary-width shaded row, which carries no blend flag, and the
     * two frames become the same except for the material's own opacity - so a
     * blend pair that comes back equal names the missing row rather than only
     * moving a checksum. Pinned to the 555/565 types and the z-buffered mode:
     * the exact rows exist only there, and the 888 output has no such table.
     */
    {.a = "scene-shade-p256-flat-persp",   .b = "scene-shade-p256-flat-persp-blend",   .equal = BR_FALSE, .pm_type = BR_PMT_RGB_555,
     .mode = RT_MODE_ZB, .device = "softrend"},
    {.a = "scene-shade-p256-flat-persp",   .b = "scene-shade-p256-flat-persp-blend",   .equal = BR_FALSE, .pm_type = BR_PMT_RGB_565,
     .mode = RT_MODE_ZB, .device = "softrend"},
    {.a = "scene-shade-p256-smooth-persp", .b = "scene-shade-p256-smooth-persp-blend", .equal = BR_FALSE, .pm_type = BR_PMT_RGB_555,
     .mode = RT_MODE_ZB, .device = "softrend"},
    {.a = "scene-shade-p256-smooth-persp", .b = "scene-shade-p256-smooth-persp-blend", .equal = BR_FALSE, .pm_type = BR_PMT_RGB_565,
     .mode = RT_MODE_ZB, .device = "softrend"},

    /*
     * The RGB-typed families' witnesses. Each differs from a neighbour that
     * cannot carry the family's defining type, so a fixture that quietly selects
     * a sibling - the failure mode both fixtures exist to rule out - fails here
     * by name instead of only moving a checksum.
     *
     * Family A (an RGB-typed colour map) is reached in both depth modes: the
     * z-sorted cells at SP_ADDR_DIVIDE from prm_t15/prm_t16, and the z-buffered
     * ones from soft_t15/soft_t16. scene-textured is the control - the same rig
     * with an INDEX_8 map.
     *
     * Family B (a textured primitive with an RGB-typed shade table) is asserted
     * at 888 against scene-textured-shade - the same rig with an INDEX_8 table,
     * which at 888 matches no shaded block and falls through to the untextured
     * one.
     */
    {.a = "scene-tex-rgb555",        .b = "scene-textured",       .equal = BR_FALSE, .pm_type = BR_PMT_RGB_555, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-tex-rgb565",        .b = "scene-textured",       .equal = BR_FALSE, .pm_type = BR_PMT_RGB_565, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-shade-rgb888",      .b = "scene-textured-shade", .equal = BR_FALSE, .pm_type = BR_PMT_RGB_888, .mode = RT_MODE_ZB,
     .device = "softrend"},

    /*
     * The size-specialised native colour maps. A 32/64/128/256/1024 square map
     * takes its own size's textureNxN row; a 512x512 or 64x32 map fails all of
     * them and reaches the arbitrary-width row. If both maps are ignored,
     * they draw the same untextured cube. This relation catches that fallback,
     * not a switch from the size-specific to the arbitrary-width kernel; the
     * per-scene checksums cover the size-specific output.
     */
    {.a = "scene-tex-rgb555-p32",     .b = "scene-tex-rgb555-p512",      .equal = BR_FALSE, .pm_type = BR_PMT_RGB_555, .mode = RT_MODE_ZB,
     .device = "softrend"},
    {.a = "scene-tex-rgb565-p64",     .b = "scene-tex-rgb565-64x32",     .equal = BR_FALSE, .pm_type = BR_PMT_RGB_565, .mode = RT_MODE_ZB,
     .device = "softrend"},
    /* The perspective flag selects which size row is taken, and the row decides
     * whether softrend subdivides the triangle, so the pair holds in both modes.
     */
    {.a = "scene-tex-rgb555-p32",     .b = "scene-tex-rgb555-p32-affine", .equal = BR_FALSE, .pm_type = BR_PMT_RGB_555, .mode = RT_ANY_MODE,
     .device = "softrend"},

    /*
     * The topology witnesses. Each is scene-flat's rig with the style changed
     * and nothing else, so a dropped render_style leaves the actor drawing
     * faces and the frame equal to scene-flat's. How the style reaches the
     * renderer is softrend's business, and glrend has no indexed rasteriser to
     * compare, so the pair is asserted there only.
     *
     * Both fields have to be spelled out; see the note on RT_ANY_TYPE above.
     * Measured, each witness differs from scene-flat in every type and both
     * depth modes, so they are asserted at RT_ANY_MODE rather than left at the
     * RT_MODE_ZB an unset field means.
     */
    {.a = "scene-edges",          .b = "scene-flat",             .equal = BR_FALSE, .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-points",         .b = "scene-flat",             .equal = BR_FALSE, .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE,
     .device = "softrend"},

    /*
     * The line and point material witnesses. Each scene holds an edge actor and
     * a point actor sharing one material, so a pair that differs by one knob of
     * that material fails here by name whatever the topology - and a pair that
     * is one actor short cannot stand in, which is why each fixture's control
     * is another two-actor scene rather than scene-edges or scene-points.
     *
     * The textured fixtures are asserted at INDEX_8 alone, and that is a
     * measurement. Every line and point table carries exactly one textured entry
     * per output format, keyed to that format's texture type - `SP_FMT_I8` wants
     * an INDEX_8 map, `SP_FMT_555` a 555, `SP_FMT_888` an RGB_888 - and
     * scene-lines-map binds an INDEX_8 one. So the map is dropped at 555 and
     * 565, which have no textured entry for it at all, and again at 888, whose
     * textured entry wants an RGB_888 map. At each of those the relation's two
     * sides are the same untextured frame.
     *
     * scene-lines-rgb888 binds one, and is the witness for that block: its
     * control is scene-lines-plain-unlit, the untextured frame its own unlit
     * white material produces, because scene-lines-plain is the lit grey one and
     * comparing against it would pass whether the map was sampled or dropped.
     *
     * The gouraud pair is asserted at 8bpp alone for the same reason, and its
     * 888 twin went with the others: the 888 textured line block carries no
     * shading, so a version of that pair at 888 would compare two frames that
     * select the same unshaded cell.
     *
     * Both fields are spelled out; see the note on RT_ANY_TYPE above.
     */
    {.a = "scene-lines-gouraud",     .b = "scene-lines-plain",         .equal = BR_FALSE, .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-lines-map",         .b = "scene-lines-plain",         .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-lines-map-gouraud", .b = "scene-lines-map",           .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-lines-map-gouraud", .b = "scene-lines-gouraud",       .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-lines-map-unlit",   .b = "scene-lines-plain-unlit",   .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_ANY_MODE,
     .device = "softrend"},
    /*
     * The 888 textured line block. It wants an RGB_888 map, so scene-lines-map
     * cannot reach it whatever the loader does with the map; scene-lines-rgb888
     * binds one, which makes this the entry that witnesses the block.
     */
    {.a = "scene-lines-rgb888",      .b = "scene-lines-plain-unlit",   .equal = BR_FALSE, .pm_type = BR_PMT_RGB_888, .mode = RT_ANY_MODE,
     .device = "softrend"},

    /*
     * The RGB-output arbitrary-width shade-table witnesses. The perspective
     * pairs are asserted at 555 and 565 in both depth modes: the z-buffered
     * cells come from soft_t15/soft_t16 and the z-sorted ones from
     * prm_t15/prm_t16, and the perspective flag changes the frame in either
     * mode. At 888 both modes reach the block from prim_t24. The flat/gouraud
     * pair is asserted in the same places. The affine twins of the two
     * RGB-typed colour maps are one flag away from the perspective fixtures, so
     * the pair is asserted wherever those are.
     */
    {.a = "scene-shade-arb-flat-persp",   .b = "scene-shade-arb-flat",   .equal = BR_FALSE, .pm_type = BR_PMT_RGB_555, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-shade-arb-flat-persp",   .b = "scene-shade-arb-flat",   .equal = BR_FALSE, .pm_type = BR_PMT_RGB_565, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-shade-arb-flat-persp",   .b = "scene-shade-arb-flat",   .equal = BR_FALSE, .pm_type = BR_PMT_RGB_888, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-shade-arb-smooth-persp", .b = "scene-shade-arb-flat-persp", .equal = BR_FALSE, .pm_type = BR_PMT_RGB_555, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-shade-arb-smooth-persp", .b = "scene-shade-arb-flat-persp", .equal = BR_FALSE, .pm_type = BR_PMT_RGB_565, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-shade-arb-smooth-persp", .b = "scene-shade-arb-flat-persp", .equal = BR_FALSE, .pm_type = BR_PMT_RGB_888, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-tex-rgb555-affine",      .b = "scene-tex-rgb555",      .equal = BR_FALSE, .pm_type = BR_PMT_RGB_555, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-tex-rgb888",             .b = "scene-textured",        .equal = BR_FALSE, .pm_type = BR_PMT_RGB_888, .mode = RT_ANY_MODE},
    {.a = "scene-tex-rgb888-affine",      .b = "scene-tex-rgb888",      .equal = BR_FALSE, .pm_type = BR_PMT_RGB_888, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-tex-rgb565-affine",      .b = "scene-tex-rgb565",      .equal = BR_FALSE, .pm_type = BR_PMT_RGB_565, .mode = RT_ANY_MODE,
     .device = "softrend"},

    /*
     * The MMX family. Every pair differs by exactly one property of one cube:
     * the perspective flag, the smoothing flag, or one of the two ROP flags
     * (`BR_MATF_DITHER`, opacity below full). A kernel that stops firing, or
     * that is selected by the wrong twin, moves one of these frames.
     */
    RT_MMX_NE("scene-mmx-uv-dither-persp", "scene-mmx-uv-dither-affine"),
    RT_MMX_NE("scene-mmx-uv-screen-persp", "scene-mmx-uv-screen-affine"),
    RT_MMX_NE("scene-mmx-uv-ditherscreen-persp", "scene-mmx-uv-ditherscreen-affine"),
    RT_MMX_NE("scene-mmx-uvc-dither-persp", "scene-mmx-uvc-dither-affine"),
    RT_MMX_NE("scene-mmx-uvc-screen-persp", "scene-mmx-uvc-screen-affine"),
    RT_MMX_NE("scene-mmx-uvc-ditherscreen-persp", "scene-mmx-uvc-ditherscreen-affine"),

    RT_MMX_NE("scene-mmx-rgb-dither-smooth", "scene-mmx-rgb-dither-flat"),
    RT_MMX_NE("scene-mmx-rgb-ditherscreen-smooth", "scene-mmx-rgb-ditherscreen-flat"),

    RT_MMX_NE("scene-mmx-rgb-dither-flat", "scene-mmx-rgb-screen-flat"),
    RT_MMX_NE("scene-mmx-rgb-ditherscreen-flat", "scene-mmx-rgb-dither-flat"),
    RT_MMX_NE("scene-mmx-uv-dither-affine", "scene-mmx-uv-screen-affine"),
    RT_MMX_NE("scene-mmx-uv-dither-affine", "scene-mmx-uv-ditherscreen-affine"),
    RT_MMX_NE("scene-mmx-uvc-dither-affine", "scene-mmx-uvc-ditherscreen-affine"),
    RT_MMX_NE("scene-mmx-uvc-screen-affine", "scene-mmx-uvc-ditherscreen-affine"),
    RT_MMX_NE("scene-mmx-uvc-dither-persp", "scene-mmx-uvc-ditherscreen-persp"),
    RT_MMX_NE("scene-mmx-uvc-screen-persp", "scene-mmx-uvc-ditherscreen-persp"),
    RT_MMX_NE("scene-mmx-uvrgb-dither-affine", "scene-mmx-uvrgb-ditherscreen-affine"),
    RT_MMX_NE("scene-mmx-uvrgb-screen-persp", "scene-mmx-uvrgb-ditherscreen-persp"),

    /*
     * The INDEX_8 ROP cross-product. The blend+fog scenes are the only fixtures
     * where all three operators meet in one primitive, so each is asserted
     * against the same rig with one of the two tables dropped - the same map,
     * the same cubes, the same camera: a kernel that applies fog but not the
     * blend table (or the reverse), or that applies them in the other order,
     * moves one of these frames.
     *
     * The z-buffered mode is where those cells are: the z-sorted half of the
     * table carries no blend or fog entry at all, so the pairs are not asserted
     * there. They cannot be asserted equal, either, and that is the fixtures'
     * own doing rather than the renderer's: a scene that binds a fog table is
     * drawn at the narrowed 4..8 camera range the fog levels need (scene.c), so
     * the two frames of a pair are different projections of the same rig and
     * comparing them in a mode that applies neither table says nothing.
     */
    {.a = "scene-blendfog-arb-persp", .b = "scene-blend-arb-persp", .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_MODE_ZB,
     .device = "softrend"},
    {.a = "scene-blendfog-arb-persp", .b = "scene-fog-arb-persp",   .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_MODE_ZB,
     .device = "softrend"},
    {.a = "scene-blendfog-arb",       .b = "scene-blend-arb",       .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_MODE_ZB,
     .device = "softrend"},
    {.a = "scene-blendfog-p2",        .b = "scene-blend-p2-persp",  .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_MODE_ZB,
     .device = "softrend"},

    /*
     * The rest of the cross-product, each against the neighbour it is one knob
     * away from: the perspective flag on the fog rows, the decal flag against
     * the same rig without it, the empty index band's flat twin, and the two
     * plain DIVIDE columns. The rows the z-sorted table cannot select are
     * asserted in the z-buffered mode alone.
     */
    {.a = "scene-fog-p2-persp",       .b = "scene-fog-p2",          .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_MODE_ZB,
     .device = "softrend"},
    {.a = "scene-fog-arb-persp",      .b = "scene-fog-arb",         .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_MODE_ZB,
     .device = "softrend"},
    {.a = "scene-fog-flat",           .b = "scene-flat",            .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_MODE_ZB,
     .device = "softrend"},
    {.a = "scene-shade-flat",         .b = "scene-shade",           .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_MODE_ZB,
     .device = "softrend"},
    {.a = "scene-idx-arb-persp",      .b = "scene-idx-arb",         .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-decal-p2-256",       .b = "scene-idx-p2-256",      .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-blend-p2-smooth",    .b = "scene-blend",            .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_MODE_ZB,
     .device = "softrend"},
    /*
     * The three cells the previous round left out, now bought;
     * see scene.c. Each is the cube of a cell whose other cubes are the scene it
     * is asserted against, so a cube that stopped selecting the entry it was
     * built for moves one of these frames.
     */
    {.a = "scene-blend-p2-flat",      .b = "scene-blend-p2-smooth", .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_MODE_ZB,
     .device = "softrend"},
    {.a = "scene-decal-arb-flat",     .b = "scene-decal-arb",       .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_MODE_ZB,
     .device = "softrend"},
    {.a = "scene-fog-p2-tex",         .b = "scene-fog-p2",          .equal = BR_FALSE, .pm_type = BR_PMT_INDEX_8, .mode = RT_MODE_ZB,
     .device = "softrend"},

    /*
     * The bump-mapping pairs; see scene.c. Each pair differs by one bump field -
     * the parallax's depth and the tiled scene's modifier - so a renderer that
     * applies it must draw two different frames and the two software paths, which
     * ignore the bump map entirely, must draw the same one. The identity-modifier
     * scene is the original bump fixture's material with its modifier written
     * explicitly, so it must stay that fixture's frame on every device.
     */
    {.a = "scene-bump-tiled-shared", .b = "scene-bump",            .equal = BR_TRUE,  .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE},
    {.a = "scene-bump-parallax",     .b = "scene-bump-parallax-off", .equal = BR_FALSE, .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE,
     .device = "glrend"},
    {.a = "scene-bump-tiled",        .b = "scene-bump-tiled-shared", .equal = BR_FALSE, .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE,
     .device = "glrend"},
    {.a = "scene-bump-parallax",     .b = "scene-bump-parallax-off", .equal = BR_TRUE,  .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-bump-tiled",        .b = "scene-bump-tiled-shared", .equal = BR_TRUE,  .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-bump-parallax",     .b = "scene-bump-parallax-off", .equal = BR_TRUE,  .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE,
     .device = "glrend1x"},
    {.a = "scene-bump-tiled",        .b = "scene-bump-tiled-shared", .equal = BR_TRUE,  .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE,
     .device = "glrend1x"},

    /*
     * The brick pair differs by bump_depth alone, so the two paths that ignore the bump map
     * must draw the same frame and glrend must not.
     */
    {.a = "scene-brick", .b = "scene-brick-parallax", .equal = BR_FALSE, .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE,
     .device = "glrend"},
    {.a = "scene-brick", .b = "scene-brick-parallax", .equal = BR_TRUE,  .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE,
     .device = "softrend"},
    {.a = "scene-brick", .b = "scene-brick-parallax", .equal = BR_TRUE,  .pm_type = RT_ANY_TYPE, .mode = RT_ANY_MODE,
     .device = "glrend1x"},
};
// clang-format on

static rt_result *rt_find_result(rt_state *st, const char *scene)
{
    for(int i = 0; i < st->nresults; ++i) {
        if(strcmp(st->results[i].scene, scene) == 0)
            return &st->results[i];
    }

    return NULL;
}

/*
 * Fixtures that must draw something.
 *
 * A frame that drew nothing is not a frame that drew correctly, and neither of
 * the checks above can tell the difference. A checksum only separates the two
 * when the stored reference is not itself blank: where it is - a fixture whose
 * feature the renderer under test refuses, or one whose surface quantises to
 * zero in five-bit channels - a blank frame matches it and reports PASS. And a
 * negative relation has the same hole from the other side: drawing nothing
 * differs from drawing something, so "scene-shade != scene-smooth" passes on
 * the most broken frame in the corpus.
 *
 * So every scene has to light at least one pixel, unless it is one of the
 * expected-blank cases below. Those are listed rather than the assertion being
 * narrowed to the scenes that pass today, so a fixture that starts rendering
 * blank fails here by name instead of moving a checksum.
 */
typedef struct rt_blank {
    const char *scene;
    br_uint_8   pm_type;
    br_uint_8   mode;

    /*
     * Only excuse the blank frame under this device, or NULL for any. A device
     * that refuses a fixture says nothing about the device under test, and the
     * refusal is a property of one driver, not of the scene.
     */
    const char *device;
} rt_blank;

/* Hand-aligned columns; held out of clang-format for the same reason as rt_relations above. */
// clang-format off
static const rt_blank rt_expected_blank[] = {
    /*
     * pentprim's own frame is blank for each of these, so there is nothing to
     * require of the driver under test. Measured with the pentprim build at
     * every bpp x mode; the light-cull fixtures are 8.3% of the screen at
     * 8bpp and 16bpp but quantise to zero in five-bit channels, which is why
     * 15bpp is the odd one.
     */
    {.scene = "scene-spot-miss",         .pm_type = BR_PMT_RGB_555, .mode = RT_ANY_MODE},
    {.scene = "scene-radius-far",        .pm_type = BR_PMT_RGB_555, .mode = RT_ANY_MODE},
    {.scene = "scene-directional-miss",  .pm_type = BR_PMT_RGB_555, .mode = RT_ANY_MODE},
    {.scene = "scene-scale-spot-off",    .pm_type = BR_PMT_RGB_555, .mode = RT_ANY_MODE},

    /*
     * pentprim draws nothing for the shade fixture in the Z-sort mode either -
     * no z-sorted block carries an indexed shade table - so the 8bpp z-sorted
     * key is two blank frames matching. scene-shade-flat is the same rig without
     * BR_MATF_SMOOTH, and it selects the z-sorted constant-intensity block there,
     * whose whole intensity is the material's index band: that band is empty
     * (index_range zero, which is what makes the untextured family reachable at
     * all), so the frame is index 0 and draws nothing.
     */
    {.scene = "scene-shade",             .pm_type = BR_PMT_INDEX_8, .mode = RT_MODE_ZS},
    {.scene = "scene-shade-flat",        .pm_type = BR_PMT_INDEX_8, .mode = RT_MODE_ZS},

    /*
     * The line topology witness under glrend, and only there.
     *
     * glrend's stored-geometry entry points refuse everything but triangles and
     * points - `br_geometry_stored_gl::render` and `renderOnScreen` return
     * BRE_FAIL for BRT_LINE - so the driver
     * draws nothing for BR_RSTYLE_EDGES. That is a glrend gap the fixture now
     * makes reachable from a file, not a property of the scene: every other
     * device here draws it, and the softrend keys in rendertest.txt record
     * that. The glrend reference entry is the blank frame the driver draws;
     * this expected-blank entry is what stops a blank frame failing the
     * draw check.
     */
    {.scene = "scene-edges",             .pm_type = RT_ANY_TYPE,    .mode = RT_ANY_MODE, .device = "glrend"},

    /*
     * The z-sorted INDEX_8 intensity-step fixture (scene-shade-i8; see scene.c).
     * Its shade table is INDEX_8 to match the 8bpp output, and glrend's shader
     * has no INDEX_8 shade table, so it draws nothing; softrend and glrend1x
     * both draw it, and the glrend reference entry is the blank frame it
     * produces. Same shape as scene-edges above: a driver gap the fixture makes
     * reachable from a file, not a property of the scene.
     */
    {.scene = "scene-shade-i8",           .pm_type = RT_ANY_TYPE,    .mode = RT_ANY_MODE, .device = "glrend"},
};
// clang-format on

static void rt_check_drawn(rt_state *st)
{
    for(int i = 0; i < st->nresults; ++i) {
        rt_result *r        = &st->results[i];
        br_boolean expected = BR_FALSE;

        for(size_t j = 0; j < BR_ASIZE(rt_expected_blank); ++j) {
            if(strcmp(rt_expected_blank[j].scene, r->scene) != 0)
                continue;

            if(rt_expected_blank[j].pm_type != RT_ANY_TYPE && rt_expected_blank[j].pm_type != st->pm_type)
                continue;

            if(rt_expected_blank[j].mode != RT_ANY_MODE && rt_expected_blank[j].mode != (st->no_depth ? RT_MODE_ZS : RT_MODE_ZB))
                continue;

            if(rt_expected_blank[j].device != NULL && strcmp(rt_expected_blank[j].device, st->device) != 0)
                continue;

            expected = BR_TRUE;
            break;
        }

        if(expected || r->coverage != 0) {
            continue;
        }

        printf("RT blank %s drew nothing of %u px where the fixture must draw\n", r->scene, r->total);
        ++st->failures;
    }
}

static void rt_check_relations(rt_state *st)
{
    for(size_t i = 0; i < BR_ASIZE(rt_relations); ++i) {
        rt_result *a = rt_find_result(st, rt_relations[i].a);
        rt_result *b = rt_find_result(st, rt_relations[i].b);

        if(a == NULL || b == NULL)
            continue;

        if(rt_relations[i].pm_type != RT_ANY_TYPE && rt_relations[i].pm_type != st->pm_type)
            continue;

        if(rt_relations[i].mode != RT_ANY_MODE && rt_relations[i].mode != (st->no_depth ? RT_MODE_ZS : RT_MODE_ZB))
            continue;

        if(rt_relations[i].device != NULL && strcmp(rt_relations[i].device, st->device) != 0)
            continue;

        br_boolean same = (a->hash == b->hash);

        if(same != rt_relations[i].equal) {
            printf("RT relation %s %s %s FAIL (%016llx vs %016llx)\n", a->scene, rt_relations[i].equal ? "==" : "!=", b->scene,
                   (unsigned long long)a->hash, (unsigned long long)b->hash);
            ++st->failures;
        } else {
            printf("RT relation %s %s %s ok\n", a->scene, rt_relations[i].equal ? "==" : "!=", b->scene);
        }
    }
}

/*
 * A softrend run must score against at least one stored entry.
 *
 * The key carries the driver token, so a softrend run that forgets
 * --reference-driver software, or names a token the table does not hold, finds
 * no key at all and scores every fixture NO-REFERENCE, which is not a failure:
 * the run reports PASS with nothing behind it. NO-REFERENCE for one key is
 * legitimate - a new fixture, or a first --bless - so the check is on the
 * total, and only a run that compared against nothing anywhere is refused.
 *
 * softrend can never be in that position by accident, so an all-NO-REFERENCE
 * softrend run is refused. A glrend or glrend1x run on a real GPU is another
 * matter: the stored entries are llvmpipe's, so *every* such run is all
 * NO-REFERENCE and refusing it would refuse a valid run. It is left as a
 * warning, and the result line carries `noreference=` either way, so a run that
 * compared against nothing is visible even where it is not a failure.
 */
static void rt_check_compared(rt_state *st)
{
    if(st->bless || st->compared != 0)
        return;

    if(strcmp(st->device, "softrend") == 0) {
        BrLogError("RT",
                   "softrend compared against none of the %d fixtures' stored entries: every one is NO-REFERENCE, so PASS asserts nothing "
                   "about the reference. Check that --reference-driver names a token the reference holds (this run looked up `%s').",
                   st->nresults, rt_lookup_driver(st));
        ++st->failures;
        return;
    }

    BrLogWarn("RT",
              "%s compared against none of the %d fixtures' stored entries, so PASS asserts nothing about the reference: they are "
              "llvmpipe's. A gate run needs the device the reference was blessed on, which for this one is "
              "LIBGL_ALWAYS_SOFTWARE=true.",
              st->device, st->nresults);
}

/* ------------------------------------------------------------------ */
/* Environment-map witness.                                           */
/* ------------------------------------------------------------------ */

/*
 * The environment-map witness, device-agnostic so it can be run under any
 * device.
 *
 * A material with BR_MATF_ENVIRONMENT_I or _L makes the core publish
 * BRT_ENVIRONMENT_INFINITE or _LOCAL as its mapping source
 * (core/v1db/prepmatl.c), and a renderer then samples a sphere map built from
 * the eye and the surface normal rather than the vertex's map coordinate. The
 * map below is 16x16 with a distinct colour per texel that names it - texel
 * (tx, ty) is RGB(tx * 8 + 1, ty * 8 + 2, 0x40) - so the bytes read back say
 * which texel a reflection fetched, whatever the driver's channel order. The
 * model is one flat triangle whose constant custom normal is (1, 1, 1)/sqrt(3),
 * so the infinite eye reflects into the same texel everywhere and there is no
 * per-vertex-versus-per-fragment interpolation difference to confound the
 * result; the environment anchor is rotated ENVW_ROT_DEG about Y, so a renderer
 * that dropped the environment matrix samples a different texel.
 *
 * The expected texel is softrend's sphere map, computed here from the same
 * inputs (drivers/softrend/mapping.c, SurfaceMapEnvironment): the incident
 * vector points from the eye to the fragment, r = 2N(N.E) - E, and
 *
 *     cu = atan2(r.x, -r.z) / (2*PI)        cv = 0.5 - r.y/2
 *
 * with no 0.5 offset on cu. The 16x16 NEAREST fetch is texel (floor(cu*16),
 * floor(cv*16)).
 *
 * A host colour map is a top-down GL upload; a device offscreen colour map is a
 * bottom-up framebuffer texture. The two sample opposite V axes, so the witness
 * renders the same scene with both and asserts both against the oracle: a
 * renderer that matched only one of the two fails here. It is its own mode -
 * rendertest --env-witness - rather than a fixture, because a device offscreen
 * cannot be carried through a .gltf.
 */
#define ENVW_MAP_SIZE 16
#define ENVW_SIZE     512
#define ENVW_ROT_DEG  BR_SCALAR(60.0)
#define ENVW_CAM_DIST BR_SCALAR(8.0)
#define ENVW_READ_X   BR_SCALAR(1.035)

typedef struct envw_state {
    br_pixelmap *offscreen;
    br_pixelmap *depth;
    br_pixelmap *host_map;
    br_pixelmap *device_map;
    br_actor    *world;
    br_actor    *camera;
    br_actor    *actor;
    br_actor    *env_anchor;
    br_camera   *camera_data;
    br_material *material;
    br_model    *model;
} envw_state;

/*
 * softrend's sphere map texel for the surface the read pixel sits on. `pixels`
 * is the cot(fov/2)-derived scale per world unit, and the anchor's
 * view_to_environment is the transpose of its ENVW_ROT_DEG Y rotation.
 */
static void envw_oracle(br_scalar pixels, br_int_32 origin_x, br_int_32 origin_y, br_int_32 x, br_int_32 y, br_boolean infinite,
                        br_int_32 *out_tx, br_int_32 *out_ty)
{
    const br_scalar angle = BR_ANGLE_DEG(ENVW_ROT_DEG);
    const br_scalar c     = BR_COS(angle);
    const br_scalar s     = BR_SIN(angle);
    br_vector3      normal, incident, r, wr;
    br_scalar       len, d, u, v;
    br_int_32       tx, ty;

    BrVector3Set(&normal, BR_SCALAR(1.0), BR_SCALAR(1.0), BR_SCALAR(1.0));
    BrVector3Normalise(&normal, &normal);

    if(infinite) {
        /* The camera is at +z, so the fragment-to-eye direction is +z; incident is -E. */
        BrVector3Set(&incident, BR_SCALAR(0.0), BR_SCALAR(0.0), BR_SCALAR(-1.0));
    } else {
        BrVector3Set(&incident, BR_DIV(BR_SUB(BR_ADD(BR_SCALAR(x), BR_SCALAR(0.5)), BR_SCALAR(origin_x)), pixels),
                     BR_NEG(BR_DIV(BR_SUB(BR_ADD(BR_SCALAR(y), BR_SCALAR(0.5)), BR_SCALAR(origin_y)), pixels)), BR_NEG(ENVW_CAM_DIST));
        BrVector3Normalise(&incident, &incident);
    }

    /* reflect(incident, normal) = incident - 2 * dot(normal, incident) * normal. */
    d = BR_MAC3(normal.v[0], incident.v[0], normal.v[1], incident.v[1], normal.v[2], incident.v[2]);
    BrVector3Set(&r, BR_SUB(incident.v[0], BR_MUL(BR_MUL(BR_SCALAR(2.0), d), normal.v[0])),
                 BR_SUB(incident.v[1], BR_MUL(BR_MUL(BR_SCALAR(2.0), d), normal.v[1])),
                 BR_SUB(incident.v[2], BR_MUL(BR_MUL(BR_SCALAR(2.0), d), normal.v[2])));

    BrVector3Set(&wr, BR_SUB(BR_MUL(c, r.v[0]), BR_MUL(s, r.v[2])), r.v[1], BR_ADD(BR_MUL(s, r.v[0]), BR_MUL(c, r.v[2])));
    BrVector3Normalise(&wr, &wr);

    len = BR_ATAN2(wr.v[0], BR_NEG(wr.v[2]));
    u   = len;
    v   = BR_SUB(BR_SCALAR(0.5), BR_MUL(BR_SCALAR(0.5), wr.v[1]));

    tx      = (br_int_32)BR_MUL(u, BR_SCALAR(ENVW_MAP_SIZE));
    ty      = (br_int_32)BR_MUL(v, BR_SCALAR(ENVW_MAP_SIZE));
    *out_tx = ((tx % ENVW_MAP_SIZE) + ENVW_MAP_SIZE) % ENVW_MAP_SIZE;
    *out_ty = ((ty % ENVW_MAP_SIZE) + ENVW_MAP_SIZE) % ENVW_MAP_SIZE;
}

/* The texel-naming colour of texel (tx, ty): blue 0x40, red (v & 7) == 1, green (v & 7) == 2. */
static br_colour envw_texel_colour(br_int_32 tx, br_int_32 ty)
{
    return BR_COLOUR_RGB((br_uint_8)(tx * 8 + 1), (br_uint_8)(ty * 8 + 2), 0x40);
}

static void envw_decode(const br_uint_8 px[4], br_int_32 *out_tx, br_int_32 *out_ty)
{
    *out_tx = -1;
    *out_ty = -1;

    for(int i = 0; i < 4; ++i) {
        if(px[i] == 0x40)
            continue;

        if((px[i] & 7) == 1)
            *out_tx = px[i] / 8;
        else if((px[i] & 7) == 2)
            *out_ty = px[i] / 8;
    }
}

static br_error envw_make_host_map(envw_state *st)
{
    br_pixelmap *pm = BrPixelmapAllocate(BR_PMT_RGBA_8888, ENVW_MAP_SIZE, ENVW_MAP_SIZE, NULL, BR_PMAF_NORMAL);

    if(pm == NULL)
        return BRE_FAIL;

    for(br_int_32 ty = 0; ty < ENVW_MAP_SIZE; ++ty)
        for(br_int_32 tx = 0; tx < ENVW_MAP_SIZE; ++tx)
            BrPixelmapPixelSet(pm, tx, ty, envw_texel_colour(tx, ty));

    BrMapUpdate(pm, BR_MAPU_ALL);
    st->host_map = pm;
    return BRE_OK;
}

static br_error envw_make_device_map(envw_state *st, br_pixelmap *screen)
{
    br_pixelmap *pm = BrPixelmapMatchTypedSized(screen, BR_PMMATCH_OFFSCREEN, BR_PMT_RGBA_8888, ENVW_MAP_SIZE, ENVW_MAP_SIZE);

    if(pm == NULL) {
        BrLogError("RT", "environment witness: could not match a %dx%d RGBA_8888 offscreen for the device map.", ENVW_MAP_SIZE, ENVW_MAP_SIZE);
        return BRE_FAIL;
    }

    pm->origin_x = pm->origin_y = 0;

    for(br_int_32 ty = 0; ty < ENVW_MAP_SIZE; ++ty) {
        for(br_int_32 tx = 0; tx < ENVW_MAP_SIZE; ++tx) {
            br_rectangle cell = {.x = (br_int_16)tx, .y = (br_int_16)ty, .w = 1, .h = 1};

            if(DevicePixelmapRectangleFill(pm, &cell, envw_texel_colour(tx, ty)) != BRE_OK) {
                BrLogError("RT", "environment witness: could not fill the device map texel (%d,%d).", tx, ty);
                return BRE_FAIL;
            }
        }
    }

    BrMapUpdate(pm, BR_MAPU_ALL);
    st->device_map = pm;
    return BRE_OK;
}

static br_error envw_build(envw_state *st, br_pixelmap *screen)
{
    static char primitive_heap[256 * 1024];
    br_vector3  normal;

    st->offscreen = BrPixelmapMatchTypedSized(screen, BR_PMMATCH_OFFSCREEN, BR_PMT_RGBA_8888, ENVW_SIZE, ENVW_SIZE);
    if(st->offscreen == NULL) {
        BrLogError("RT", "environment witness: could not match a %dx%d RGBA_8888 offscreen.", ENVW_SIZE, ENVW_SIZE);
        return BRE_FAIL;
    }

    st->offscreen->origin_x = st->offscreen->origin_y = (br_int_16)(ENVW_SIZE / 2);

    if((st->depth = BrPixelmapMatch(st->offscreen, BR_PMMATCH_DEPTH_16)) == NULL) {
        BrLogError("RT", "environment witness: could not match a depth buffer for the offscreen.");
        return BRE_FAIL;
    }

    /*
     * The witness gets a renderer of its own, bound to the RGBA_8888 offscreen
     * it reads back from: the material's stored state is built against the
     * renderer's output, so it has to be this one and not the demo's.
     */
    BrRendererBegin(st->offscreen, NULL, NULL, primitive_heap, sizeof(primitive_heap));

    if(envw_make_host_map(st) != BRE_OK)
        return BRE_FAIL;

    if(envw_make_device_map(st, screen) != BRE_OK)
        return BRE_FAIL;

    st->material = BrMaterialAllocate("rendertest-env-witness");
    st->model    = BrModelAllocate("rendertest-env-witness", 3, 1);
    if(st->material == NULL || st->model == NULL) {
        BrLogError("RT", "environment witness: could not allocate the material or model.");
        return BRE_FAIL;
    }

    st->material->colour     = BR_COLOUR_RGB(255, 255, 255);
    st->material->opacity    = 255;
    st->material->colour_map = st->host_map;
    st->material->flags &= ~BR_MATF_LIGHT;
    BrMatrix23Identity(&st->material->map_transform);

    BrVector3Set(&st->model->vertices[0].p, BR_SCALAR(-3.0), BR_SCALAR(-2.0), BR_SCALAR(0.0));
    BrVector3Set(&st->model->vertices[1].p, BR_SCALAR(3.0), BR_SCALAR(-2.0), BR_SCALAR(0.0));
    BrVector3Set(&st->model->vertices[2].p, BR_SCALAR(0.0), BR_SCALAR(4.0), BR_SCALAR(0.0));

    st->model->flags |= BR_MODF_CUSTOM_NORMALS;
    BrVector3Set(&normal, BR_SCALAR(1.0), BR_SCALAR(1.0), BR_SCALAR(1.0));
    BrVector3Normalise(&normal, &normal);
    for(int i = 0; i < 3; ++i) {
        st->model->vertices[i].n.v[0] = BrScalarToFraction(normal.v[0]);
        st->model->vertices[i].n.v[1] = BrScalarToFraction(normal.v[1]);
        st->model->vertices[i].n.v[2] = BrScalarToFraction(normal.v[2]);
    }

    st->model->faces[0].vertices[0] = 0;
    st->model->faces[0].vertices[1] = 1;
    st->model->faces[0].vertices[2] = 2;
    st->model->faces[0].material    = st->material;

    BrMaterialUpdate(st->material, BR_MATU_ALL);
    BrModelUpdate(st->model, BR_MODU_ALL);

    st->world          = BrActorAllocate(BR_ACTOR_NONE, NULL);
    st->camera         = BrActorAdd(st->world, BrActorAllocate(BR_ACTOR_CAMERA, NULL));
    st->camera->t.type = BR_TRANSFORM_MATRIX34;
    BrMatrix34Translate(&st->camera->t.t.mat, BR_SCALAR(0.0), BR_SCALAR(0.0), ENVW_CAM_DIST);
    st->camera_data         = st->camera->type_data;
    st->camera_data->aspect = BR_SCALAR(1.0);

    st->actor           = BrActorAdd(st->world, BrActorAllocate(BR_ACTOR_MODEL, NULL));
    st->actor->t.type   = BR_TRANSFORM_IDENTITY;
    st->actor->model    = st->model;
    st->actor->material = st->material;

    st->env_anchor         = BrActorAdd(st->world, BrActorAllocate(BR_ACTOR_NONE, NULL));
    st->env_anchor->t.type = BR_TRANSFORM_MATRIX34;
    BrMatrix34RotateY(&st->env_anchor->t.t.mat, BR_ANGLE_DEG(ENVW_ROT_DEG));
    BrEnvironmentSet(st->env_anchor);

    return BRE_OK;
}

/* Render the environment scene with `map` and assert the read texel against softrend's. */
static br_error envw_check(envw_state *st, br_pixelmap *map, br_uint_32 flag, br_boolean infinite, const char *label)
{
    br_rectangle whole = {.x = -st->offscreen->origin_x, .y = -st->offscreen->origin_y, .w = st->offscreen->width, .h = st->offscreen->height};
    br_pixelmap     *readback;
    const br_uint_8 *px;
    br_int_32        cx = st->offscreen->width / 2;
    br_int_32        cy = st->offscreen->height / 2;
    br_scalar        pixels, fov;
    br_int_32        rx, want_tx, want_ty, got_tx, got_ty;

    fov = st->camera_data->field_of_view;
    pixels = BR_DIV(BR_MUL(BR_DIV(BR_COS(fov / 2), BR_SIN(fov / 2)), BR_SCALAR(st->offscreen->height)), BR_MUL(BR_SCALAR(2.0), ENVW_CAM_DIST));
    rx = cx + (br_int_32)BR_MUL(ENVW_READ_X, pixels);

    if(rx <= cx || rx >= st->offscreen->width) {
        BrLogError("RT", "environment witness: the read pixel %d is outside the offscreen %dx%d.", rx, st->offscreen->width, st->offscreen->height);
        return BRE_FAIL;
    }

    envw_oracle(pixels, st->offscreen->origin_x, st->offscreen->origin_y, rx, cy, infinite, &want_tx, &want_ty);

    st->material->flags &= ~(BR_MATF_ENVIRONMENT_I | BR_MATF_ENVIRONMENT_L);
    st->material->flags |= flag;
    st->material->colour_map = map;
    BrMaterialUpdate(st->material, BR_MATU_ALL);

    if(DevicePixelmapRectangleFill(st->offscreen, &whole, BR_COLOUR_RGB(0, 0, 0)) != BRE_OK)
        return BRE_FAIL;

    BrPixelmapFill(st->depth, 0xffffffff);
    BrZbSceneRender(st->world, st->camera, st->offscreen, st->depth);

    readback = BrPixelmapAllocate(BR_PMT_RGBA_8888, st->offscreen->width, st->offscreen->height, NULL, BR_PMAF_NORMAL);
    {
        br_rectangle src = whole;
        br_point     dst = {0, 0};

        if(readback == NULL ||
           DevicePixelmapRectangleCopyFrom((br_device_pixelmap *)st->offscreen, &dst, (br_device_pixelmap *)readback, &src) != BRE_OK) {
            BrPixelmapFree(readback);
            return BRE_FAIL;
        }
    }

    px = (const br_uint_8 *)readback->pixels + cy * readback->row_bytes + rx * 4;
    envw_decode(px, &got_tx, &got_ty);

    if(got_tx != want_tx || got_ty != want_ty) {
        BrLogError("RT", "environment witness: %s (%s) sampled the map texel (%d,%d), but softrend's sphere map names (%d,%d) [read back %02x %02x %02x %02x].",
                   label, infinite ? "infinite eye" : "local eye", got_tx, got_ty, want_tx, want_ty, px[0], px[1], px[2], px[3]);
        BrPixelmapFree(readback);
        return BRE_FAIL;
    }

    BrLogInfo("RT", "environment witness: %s (%s) sampled texel (%d,%d) as softrend does.", label, infinite ? "infinite eye" : "local eye",
              got_tx, got_ty);
    BrPixelmapFree(readback);
    return BRE_OK;
}

static void envw_fini(envw_state *st)
{
    BrEnvironmentSet(NULL);
    BrRendererEnd();

    if(st->host_map != NULL)
        BrPixelmapFree(st->host_map);

    if(st->device_map != NULL)
        BrPixelmapFree(st->device_map);

    if(st->depth != NULL)
        BrPixelmapFree(st->depth);

    if(st->offscreen != NULL)
        BrPixelmapFree(st->offscreen);

    if(st->material != NULL)
        BrMaterialFree(st->material);

    if(st->model != NULL)
        BrModelFree(st->model);

    if(st->world != NULL)
        BrActorFree(st->world);

    memset(st, 0, sizeof(*st));
}

static br_error rt_env_witness_run(rt_demo *demo)
{
    envw_state state = {0};
    br_error   r     = BRE_FAIL;

    if(envw_build(&state, demo->_screen) != BRE_OK) {
        BrLogError("RT", "environment witness: could not build the scene (does the device allow a %dx%d RGBA_8888 offscreen?).", ENVW_SIZE,
                   ENVW_SIZE);
        goto out;
    }

    if(envw_check(&state, state.host_map, BR_MATF_ENVIRONMENT_I, BR_TRUE, "host map") != BRE_OK)
        goto out;

    if(envw_check(&state, state.host_map, BR_MATF_ENVIRONMENT_L, BR_FALSE, "host map") != BRE_OK)
        goto out;

    if(envw_check(&state, state.device_map, BR_MATF_ENVIRONMENT_I, BR_TRUE, "device offscreen map") != BRE_OK)
        goto out;

    if(envw_check(&state, state.device_map, BR_MATF_ENVIRONMENT_L, BR_FALSE, "device offscreen map") != BRE_OK)
        goto out;

    BrLogInfo("RT", "environment witness passed (host and device offscreen maps sample softrend's sphere-map texels for both eyes).");
    r = BRE_OK;

out:
    envw_fini(&state);
    return r;
}

/* ------------------------------------------------------------------ */
/* Demo callbacks.                                                    */
/* ------------------------------------------------------------------ */

static br_error rt_app_init(rt_demo *demo)
{
    /*
     * No parent: the demo context is this application's own, not a BRender
     * resource, so the state is freed by rt_app_fini().
     */
    rt_state *st = BrResAllocate(NULL, sizeof(rt_state), BR_MEMORY_APPLICATION);
    demo->user   = st;

    /* Vulkan witnesses build their own scenes and the front screen has no GL context. */
    if(rt_cfg_vulkan)
        return BRE_OK;

    if(demo->hw_accel) {
        st->window = BrSDL3UtilGetWindow(demo->_screen);

        st->gl.ReadPixels  = (br_capture_pfn_ReadPixels)SDL_GL_GetProcAddress("glReadPixels");
        st->gl.ReadBuffer  = (br_capture_pfn_ReadBuffer)SDL_GL_GetProcAddress("glReadBuffer");
        st->gl.BindTexture = (br_capture_pfn_BindTexture)SDL_GL_GetProcAddress("glBindTexture");
        st->gl.GetTexImage = (br_capture_pfn_GetTexImage)SDL_GL_GetProcAddress("glGetTexImage");
        st->gl.PixelStorei = (br_capture_pfn_PixelStorei)SDL_GL_GetProcAddress("glPixelStorei");
        st->GetString      = (rt_pfn_GetString)SDL_GL_GetProcAddress("glGetString");

        if(st->gl.ReadPixels == NULL && st->gl.GetTexImage == NULL) {
            BrLogError("RT", "No glReadPixels or glGetTexImage; hardware checksum unavailable");
            return BRE_FAIL;
        }

        if(st->GetString != NULL) {
            const char *r = (const char *)st->GetString(RT_GL_RENDERER);

            if(r != NULL) {
                size_t n = strcspn(r, " (");

                /*
                 * The token is a component of every key this run builds, so one
                 * that does not fit is refused rather than shortened: shortened,
                 * it records another driver's reference and the run passes on a
                 * table that was never written for it.
                 */
                if(n >= sizeof(st->driver)) {
                    BrLogError("RT", "GL_RENDERER `%s' is %zu characters, more than the %zu a driver token holds", r, n, sizeof(st->driver));
                    return BRE_FAIL;
                }

                memcpy(st->driver, r, n);
                st->driver[n] = '\0';
                BrLogInfo("RT", "GL_RENDERER=%s", r);
            }
        }

        if(st->driver[0] == '\0')
            snprintf(st->driver, sizeof(st->driver), "%s", "unknown");
    } else {
        snprintf(st->driver, sizeof(st->driver), "%s", RT_SOFT_DRIVER);
    }

    /*
     * Say which class this run scores against before anything else can fail.
     * The reference holds an entry per class, so the first question about a
     * failure is which one it was, and a run that dies before its result line
     * would otherwise leave that to be inferred from the build.
     *
     * rt_cfg_device rather than st->device: the state is filled in a few lines
     * below, and this belongs before anything in the run can fail.
     */
    printf("RT fp-class=%s device=%s driver=%s\n", RT_FP_CLASS, rt_cfg_device, st->driver);

    /*
     * The configuration was parsed in main(); the demo owns the lifecycle, so
     * copy it into the state that will live for the run. The frame size and the
     * depth mode are the run args' own, which main() seeded and the parse may
     * have overridden; the key is built from them, so they have to be the size
     * the frame was actually rendered at.
     */
    {
        st->device   = rt_cfg_device;
        st->pm_type  = demo->colour_buffer->type;
        st->width    = RT_WIDTH;
        st->height   = RT_HEIGHT;
        st->warmup   = rt_cfg_warmup;
        st->no_depth = rt_cfg_no_depth;
        st->bless    = rt_cfg_bless;
        st->env_ok   = 1;
        st->scenes   = BrResAllocate(st, sizeof(rt_scene) * RT_MAX_SCENES, BR_MEMORY_APPLICATION);
        st->results  = BrResAllocate(st, sizeof(rt_result) * RT_MAX_SCENES, BR_MEMORY_APPLICATION);
        st->expects  = BrResAllocate(st, sizeof(rt_expect) * RT_MAX_ENTRIES, BR_MEMORY_APPLICATION);
        st->nscenes  = rt_cfg_nscenes;
        st->nresults = 0;
        st->compared = 0;
        st->nexpects = 0;
        st->failures = 0;

        /*
         * The path is a fixed buffer and this is the last point it can be
         * refused. Truncated, it names a different file - one that may exist,
         * in which case the run scores against a table it never asked for - and
         * if it does not, the failed open is the absent reference that
         * rt_load_reference() no longer treats as usable.
         */
        if(strlen(rt_cfg_reference) >= sizeof(st->reference)) {
            BrLogError("RT", "--reference `%s' is %zu characters, more than the %zu a reference path holds", rt_cfg_reference,
                       strlen(rt_cfg_reference), sizeof(st->reference));
            return BRE_FAIL;
        }

        snprintf(st->reference, sizeof(st->reference), "%s", rt_cfg_reference);
        snprintf(st->ppm_dir, sizeof(st->ppm_dir), "%s", rt_cfg_ppm_dir);

        /* The same refusal for the substituted token; see the GL_RENDERER one. */
        {
            const char *token = rt_cfg_ref_driver != NULL ? rt_cfg_ref_driver : "";

            if(strlen(token) >= sizeof(st->reference_driver)) {
                BrLogError("RT", "--reference-driver `%s' is %zu characters, more than the %zu a driver token holds", token, strlen(token),
                           sizeof(st->reference_driver));
                return BRE_FAIL;
            }

            memcpy(st->reference_driver, token, strlen(token) + 1);
        }

        for(int i = 0; i < st->nscenes; ++i) {
            /*
             * The name is a fixed buffer and it is what the reference key is
             * built from, so a name that does not fit is refused rather than
             * shortened. Shortened, the key names a different fixture, and the
             * key-length check in rt_make_key() cannot see it: the key built
             * from the shortened name is inside RT_MAX_KEY and passes.
             */
            if(strlen(rt_cfg_scenes[i]) >= sizeof(st->scenes[i].name)) {
                BrLogError("RT", "scene `%s' is %zu characters, more than the %zu a fixture name holds; it is not truncated to fit",
                           rt_cfg_scenes[i], strlen(rt_cfg_scenes[i]), sizeof(st->scenes[i].name));
                return BRE_FAIL;
            }

            snprintf(st->scenes[i].name, sizeof(st->scenes[i].name), "%s", rt_cfg_scenes[i]);
            snprintf(st->scenes[i].path, sizeof(st->scenes[i].path), "%s/%s.gltf", rt_cfg_scene_dir, rt_cfg_scenes[i]);
        }

        if(demo->hw_accel)
            st->env_ok = 1; /* the driver token above keys the reference */
    }

    /*
     * --env-witness is a run of its own: no reference and no fixture. The
     * witness builds its scene and asserts it against softrend's sphere map
     * rather than against a stored checksum; see rt_env_witness_run().
     */
    if(rt_cfg_env_witness || rt_cfg_mip_witness)
        return BRE_OK;

    if(st->env_ok && rt_load_reference(st) != BRE_OK)
        return BRE_FAIL;

    if(rt_load_scene(st, demo, 0) != BRE_OK)
        return BRE_FAIL;

    return BRE_OK;
}

/*
 * One frame of a scene; the world, camera and order table are already set up.
 */
static void rt_render_frame(rt_state *st, rt_demo *demo)
{
    BrRendererFrameBegin();

    BrPixelmapFill(demo->colour_buffer, demo->clear_colour);

    /*
     * --no-depth takes the Z-sort path, which binds no depth buffer. That is
     * the path the MMX 555/565 rasterisers have to be kept off: they are all
     * z rasterisers and fault when the depth base is left unset.
     */
    if(st->no_depth) {
        BrZsSceneRender(demo->world, demo->camera, demo->colour_buffer);
    } else {
        BrPixelmapFill(demo->depth_buffer, 0xFFFFFFFF);
        BrZbSceneRender(demo->world, demo->camera, demo->colour_buffer, demo->depth_buffer);
    }

    BrRendererFrameEnd();
}

/*
 * The whole run. The two witnesses are one-shot modes; otherwise every scene is
 * rendered in turn, warmup frames first and the captured frame last.
 */
static int rt_run(rt_demo *demo)
{
    rt_state *st = demo->user;

    /*
     * Both witnesses begin a renderer of their own, on their own offscreen, so
     * the one begun on the colour buffer is ended first.
     */
    if(rt_cfg_vk_witness) {
        BrRendererEnd();

        if(rt_vk_witness_run(demo) != BRE_OK)
            g_failed = 1;

        printf("RT result=%s failures=%d\n", g_failed ? "FAIL" : "PASS", g_failed ? 1 : 0);
        return g_failed;
    }

    if(rt_cfg_pm_witness) {
        BrRendererEnd();

        if(rt_pm_witness_run(demo) != BRE_OK)
            g_failed = 1;

        printf("RT result=%s failures=%d\n", g_failed ? "FAIL" : "PASS", g_failed ? 1 : 0);
        return g_failed;
    }

    if(rt_cfg_material_witness) {
        if(rt_material_witness_run(demo) != BRE_OK)
            g_failed = 1;

        printf("RT result=%s failures=%d\n", g_failed ? "FAIL" : "PASS", g_failed ? 1 : 0);
        return g_failed;
    }

    if(rt_cfg_parallax_witness) {
        BrRendererEnd();

        if(rt_parallax_witness_run(demo, rt_cfg_vulkan ? "vkrend" : rt_cfg_device) != BRE_OK)
            g_failed = 1;

        printf("RT result=%s failures=%d\n", g_failed ? "FAIL" : "PASS", g_failed ? 1 : 0);
        return g_failed;
    }

    if(rt_cfg_bump_witness) {
        BrRendererEnd();

        if(rt_bump_witness_run(demo, rt_cfg_vulkan ? "vkrend" : rt_cfg_device) != BRE_OK)
            g_failed = 1;

        printf("RT result=%s failures=%d\n", g_failed ? "FAIL" : "PASS", g_failed ? 1 : 0);
        return g_failed;
    }

    /*
     * The two tangent witnesses are preparations rather than frames: nothing is drawn, and
     * the model's prepared data is what they assert on. The renderer is ended first for that
     * reason - BrModelUpdate would otherwise build a stored model from the prepared one and
     * release it when the renderer's copy does not share it.
     */
    if(rt_cfg_tangent_witness || rt_cfg_tangent_data_witness) {
        BrRendererEnd();

        if(rt_cfg_tangent_witness && rt_tangent_witness_run(demo) != BRE_OK)
            g_failed = 1;

        if(rt_cfg_tangent_data_witness && rt_tangent_data_witness_run(demo) != BRE_OK)
            g_failed = 1;

        printf("RT result=%s failures=%d\n", g_failed ? "FAIL" : "PASS", g_failed ? 1 : 0);
        return g_failed;
    }

    if(rt_cfg_wf_witness) {
        BrRendererEnd();

        if(rt_wf_witness_run(demo) != BRE_OK)
            g_failed = 1;

        printf("RT result=%s failures=%d\n", g_failed ? "FAIL" : "PASS", g_failed ? 1 : 0);
        return g_failed;
    }

    if(rt_cfg_2d_witness) {
        BrRendererEnd();

        if(rt_2d_witness_run(demo) != BRE_OK)
            g_failed = 1;

        printf("RT result=%s failures=%d\n", g_failed ? "FAIL" : "PASS", g_failed ? 1 : 0);
        return g_failed;
    }

    if(rt_cfg_env_witness) {
        BrRendererEnd();

        if(rt_env_witness_run(demo) != BRE_OK)
            g_failed = 1;

        printf("RT result=%s failures=%d\n", g_failed ? "FAIL" : "PASS", g_failed ? 1 : 0);
        return g_failed;
    }

    if(rt_cfg_mip_witness) {
        BrRendererEnd();

        if(rt_mip_witness_run(demo, rt_cfg_device) != BRE_OK)
            g_failed = 1;

        printf("RT result=%s failures=%d\n", g_failed ? "FAIL" : "PASS", g_failed ? 1 : 0);
        return g_failed;
    }

    if(rt_cfg_ms_witness) {
        BrRendererEnd();

        if(rt_ms_witness_run(demo, rt_cfg_vulkan ? "vkrend" : rt_cfg_device) != BRE_OK)
            g_failed = 1;

        printf("RT result=%s failures=%d\n", g_failed ? "FAIL" : "PASS", g_failed ? 1 : 0);
        return g_failed;
    }

    for(;;) {
        for(int i = 0; i <= st->warmup; ++i)
            rt_render_frame(st, demo);

        rt_finish_scene(st, demo);
        ++st->scene_index;

        if(st->scene_index >= st->nscenes) {
            rt_check_drawn(st);
            rt_check_relations(st);
            rt_check_compared(st);

            if(st->bless)
                rt_write_reference(st);

            if(st->failures != 0)
                g_failed = 1;

            printf("RT result=%s failures=%d noreference=%d\n", st->failures == 0 ? "PASS" : "FAIL", st->failures, st->noreference);
            break;
        }

        rt_unload_scene(st, demo);

        if(rt_load_scene(st, demo, st->scene_index) != BRE_OK) {
            g_failed = 1;
            break;
        }
    }

    return g_failed;
}

/*
 * The grey shade ramp is the only thing the state owns that the resource chain
 * does not.
 */
static void rt_app_fini(rt_demo *demo)
{
    rt_state *st = demo->user;

    if(st == NULL)
        return;

    if(st->shade_palette != NULL)
        BrPixelmapFree(st->shade_palette);

    BrResFree(st);
    demo->user = NULL;
}

/* ------------------------------------------------------------------ */
/* The application: its own loop, no demo framework.                  */
/* ------------------------------------------------------------------ */

/*
 * Primitive heap - used by the z-buffered renderer to defer drawing of blended
 * primitives. The same size brdemo uses: the driver takes it as one flat block.
 */
static uint8_t rt_primitive_heap[8192 * 1024];

struct br_device *BR_EXPORT BrDrv1SoftPrimBegin(const char *arguments);
struct br_device *BR_EXPORT BrDrv1SoftRendBegin(const char *arguments);

void _BrBeginHook(void) // NOLINT(*-reserved-identifier)
{
    struct br_device *sdl = NULL;

    BrDevAddStatic(&sdl, BrDrv1SDL3Begin, NULL);
    BrDevAddStatic(NULL, BrDrv1GLBegin, NULL);
    BrDevAddStatic(NULL, BrDrv1GL1xBegin, NULL);
    BrDevAddStatic(NULL, BrDrv1SoftPrimBegin, NULL);
    BrDevAddStatic(NULL, BrDrv1SoftRendBegin, NULL);

    if(sdl != NULL) {
        char buf[48];
        BrSprintfN(buf, sizeof(buf), "VKREND_INIT_DEVICE=%" PRIuPTR, (br_uintptr_t)sdl);
        BrDevAddStatic(NULL, BrDrv1VkBegin, buf);
    }
}

void _BrEndHook(void) // NOLINT(*-reserved-identifier)
{
}

/*
 * The screen. The hardware one first unless the software device was asked for;
 * no fallback when the run requires hardware, because its reference keys name a
 * GL driver.
 */
/*
 * The screen. The hardware one first unless the software device was asked for;
 * no fallback when the run requires hardware, because its reference keys name a
 * GL driver.
 */
static br_error rt_create_window(rt_demo *demo)
{
    br_error   err;
    br_boolean software = strcmp(rt_cfg_device, "softrend") == 0;

    if(software)
        goto try_software;

    // clang-format off
    err = BrDevBeginVar(&demo->_screen,              "SDL3",
                        BRT_WIDTH_I32,               RT_WIDTH,
                        BRT_HEIGHT_I32,              RT_HEIGHT,
                        BRT_WINDOW_NAME_CSTR,        "BRender render test",
                        BRT_HIDPI_B,                 BR_TRUE,
                        BRT_RESIZABLE_B,             BR_TRUE,
                        BRT_OPENGL_B,                rt_cfg_vulkan ? BR_FALSE : BR_TRUE,
                        BRT_VULKAN_B,                rt_cfg_vulkan ? BR_TRUE : BR_FALSE,
                        BRT_OPENGL_DEVICE_NAME_CSTR, rt_cfg_device,
                        BR_NULL_TOKEN);
    // clang-format on

    if(err == BRE_OK) {
        /*
         * Only the OpenGL path owns a GL context to set a swap interval on.
         */
        if(!rt_cfg_vulkan)
            SDL_GL_SetSwapInterval(1);

        demo->hw_accel = BR_TRUE;
        return err;
    }

    BrLogError("RT", "Unable to create a hardware-accelerated window for device `%s', and this run requires one.", rt_cfg_device);
    return err;

try_software:
    // clang-format off
    err = BrDevBeginVar(&demo->_screen,       "SDL3",
                        BRT_WIDTH_I32,        RT_WIDTH,
                        BRT_HEIGHT_I32,       RT_HEIGHT,
                        BRT_WINDOW_NAME_CSTR, "BRender render test",
                        BRT_HIDPI_B,          BR_FALSE,
                        BRT_RESIZABLE_B,      BR_TRUE,
                        BRT_OPENGL_B,         BR_FALSE,
                        BR_NULL_TOKEN);
    // clang-format on
    if(err != BRE_OK)
        BrLogError("RT", "Unable to create window.");

    demo->hw_accel = BR_FALSE;
    return err;
}

/*
 * The colour and depth buffers. The software colour type is INDEX_8 unless
 * --bpp named one, which is what every stored softrend entry is; the hardware
 * type is the driver's own unless --bpp named one.
 */
static br_error rt_resize_buffers(rt_demo *demo)
{
    if(!demo->hw_accel) {
        const br_uint_8      software_type = (rt_cfg_pm_type == BR_PMT_MAX) ? BR_PMT_INDEX_8 : rt_cfg_pm_type;
        const br_token_value tv[]          = {
            {.t = BRT_WIDTH_I32,      .v = {.i32 = RT_WIDTH}    },
            {.t = BRT_HEIGHT_I32,     .v = {.i32 = RT_HEIGHT}   },
            {.t = BRT_PIXEL_TYPE_U8,  .v = {.u8 = software_type}},
            {.t = BRT_PIXEL_BITS_I32, .v = {.i32 = 16}          },
            {.t = BR_NULL_TOKEN,      .v = {}                   },
        };
        return BrPixelmapResizeBuffersTV(demo->_screen, &demo->colour_buffer, &demo->depth_buffer, tv);
    }

    br_token_value tv[4];
    int            n = 0;

    tv[n].t       = BRT_WIDTH_I32;
    tv[n++].v.i32 = RT_WIDTH;
    tv[n].t       = BRT_HEIGHT_I32;
    tv[n++].v.i32 = RT_HEIGHT;

    if(rt_cfg_pm_type != BR_PMT_MAX) {
        tv[n].t      = BRT_PIXEL_TYPE_U8;
        tv[n++].v.u8 = rt_cfg_pm_type;
    }

    tv[n].t = BR_NULL_TOKEN;

    return BrPixelmapResizeBuffersTV(demo->_screen, &demo->colour_buffer, &demo->depth_buffer, tv);
}

/* Laid out as a grid so the set reads as one list; held out of clang-format, which would put one name per line. */
// clang-format off
static const char *const rt_default_scenes[] = {
    "scene-spot-hit",   "scene-spot-miss", "scene-spot-hit-miss",  "scene-radius-near", "scene-radius-far",      "scene-scaled",
    "scene-view-space", "scene-colour",    "scene-colour-ambient", "scene-colour-two",  "scene-directional",     "scene-directional-miss",
    "scene-specular",   "scene-unlit",     "scene-unlit-plain",    "scene-scale-spot",  "scene-scale-direction", "scene-scale-spot-off",

    /*
     * The light cutoff-volume fixtures; see scene.c. A vertex inside a region is
     * lit fully and fades linearly to nothing over the falloff distance beyond a
     * boundary. `-cut` is the same region with no fade at all (a different
     * accumulation path) and `-off` carries no volume, so a volume that silently
     * stops being applied moves a frame.
     */
    "scene-light-volume", "scene-light-volume-cut", "scene-light-volume-off",

    /* The render-feature fixtures; see scene.c. */
    "scene-flat",       "scene-smooth",    "scene-textured",       "scene-textured-shade", "scene-persp",        "scene-persp-shade",
    "scene-tex-arb",    "scene-tex-32",     "scene-shade",          "scene-decal",       "scene-fog",             "scene-blend",
    "scene-dither",     "scene-alpha",
    "scene-mip",        "scene-mip-off",
    "scene-shade-rgb555", "scene-shade-rgb555-flat", "scene-shade-rgb565", "scene-shade-rgb565-flat",
    "scene-shade-rgb888", "scene-tex-rgb555", "scene-tex-rgb565", "scene-tex-rgb888", "scene-textured-shade-converted",
    "scene-blend-off",

    /*
     * The alpha-blended sprite: a BR_PMT_RGBA_8888 colour map whose fourth byte
     * is the fragment's blend. It is the only scene that binds such a map, so it
     * is the whole of softprim's RGBA_8888 family's witness; see scene.c.
     */
    "scene-rgba-blend",

    /*
     * The RGB-output arbitrary-width shade-table fixtures and the affine twins
     * of the two RGB-typed colour maps; see scene.c. The first three carry
     * one cube per output format, so each is the witness at its own --bpp.
     */
    "scene-shade-arb-flat", "scene-shade-arb-flat-persp", "scene-shade-arb-smooth-persp",
    "scene-tex-rgb555-affine", "scene-tex-rgb565-affine", "scene-tex-rgb888-affine",

    /*
     * The size-specialised native colour maps; see scene.c. A 32/64/128/256/1024
     * square map takes its size's textureNxN row, and a 512x512 or 64x32 one
     * falls through to the arbitrary-width row, so the set is the size table and
     * the fall-through it sits above.
     */
    "scene-tex-rgb555-p32", "scene-tex-rgb555-p32-affine", "scene-tex-rgb555-p512",
    "scene-tex-rgb565-p64", "scene-tex-rgb565-64x32",

    /*
     * The z-sorted INDEX_8 intensity-step fixture; see scene.c. Its shade table
     * steps one output index per intensity row, so it moves when the z-sorted
     * interpolated-intensity span's per-pixel step drifts by one 16.16 unit.
     */
    "scene-shade-i8",

    /*
     * The normal (bump) mapping pair; see scene.c. It is also the glTF round trip's
     * witness: mkres saves material.normalTexture from the material's bump_map and
     * rendertest loads it back, so both halves of the format are exercised here.
     */
    "scene-bump", "scene-bump-off", "scene-bump-parallax", "scene-bump-parallax-off",
    "scene-bump-tiled", "scene-bump-tiled-shared",

    /*
     * The brick lattice, for the eye rather than the checksum: one wall with the parallax
     * off and on. Its albedo, its height and its normal come from one field in scene.c, so
     * the mortar that is drawn and the mortar that is carved cannot disagree.
     */
    "scene-brick", "scene-brick-parallax",

    /*
     * The 256x256 RGB shade-table fixtures; see scene.c. pentprim draws these
     * from perspi.h rather than the arbitrary-width family above, so they are
     * the witness for that cell and only --bpp 15/16 exercise it - the other
     * two output formats do not reach it.
     */
    "scene-shade-p256-flat-persp", "scene-shade-p256-smooth-persp", "scene-shade-p256-flat-persp-blend",
    "scene-shade-p256-smooth-persp-blend",

    /*
     * The topology witnesses; see scene.c. Non-triangle topologies have no
     * witness without them, because the style they need is actor state and no
     * glTF path carried it before BR_actors.
     */
    "scene-edges",
    "scene-points",
    "scene-wireframe",

    /*
     * The line and point material states; see scene.c. Each scene carries an
     * edge actor and a point actor sharing one material, so one scene witnesses
     * both topologies - and the two plain fixtures are the controls the others
     * are one knob away from.
     */
    "scene-lines-plain",       "scene-lines-gouraud", "scene-lines-map", "scene-lines-map-gouraud", "scene-lines-plain-unlit",
    "scene-lines-map-unlit",   "scene-lines-rgb555", "scene-lines-rgb565", "scene-lines-rgb888",

    /*
     * The MMX 555/565 family. pentprim walks the MMX table before the general
     * one, and its sixteen kernel names cover dithered, screendoor and
     * dithered-screendoor twins of the textured, flat, gouraud and untextured
     * blocks - seven of which had no witness anywhere in the tree. One scene
     * per cube state, so that a frame names the one state that moved it: a
     * scene can carry several materials - each cube's actor material
     * round-trips through cgltf_node::brender_material - but then its one
     * checksum would say only that one of the cubes changed. See scene.c.
     */
    "scene-mmx-rgb-dither-smooth",        "scene-mmx-rgb-dither-flat",        "scene-mmx-rgb-screen-flat",
    "scene-mmx-rgb-ditherscreen-smooth",  "scene-mmx-rgb-ditherscreen-flat",

    "scene-mmx-uv-dither-persp",          "scene-mmx-uv-dither-affine",
    "scene-mmx-uv-screen-persp",          "scene-mmx-uv-screen-affine",
    "scene-mmx-uv-ditherscreen-persp",    "scene-mmx-uv-ditherscreen-affine",

    "scene-mmx-uvc-persp",                "scene-mmx-uvc-dither-persp",        "scene-mmx-uvc-dither-affine",
    "scene-mmx-uvc-screen-persp",         "scene-mmx-uvc-screen-affine",
    "scene-mmx-uvc-ditherscreen-persp",   "scene-mmx-uvc-ditherscreen-affine",

    "scene-mmx-uvrgb-dither-affine",      "scene-mmx-uvrgb-screen-persp",
    "scene-mmx-uvrgb-ditherscreen-persp", "scene-mmx-uvrgb-ditherscreen-affine",

    /*
     * The INDEX_8 ROP cross-product; see scene.c. The blend+fog group is the
     * only place the `shade -> fog -> blend` order runs inside one
     * primitive, so it is bought before the rest of the cross-product, and each
     * of those three scenes carries the three shading modes as three cubes.
     */
    "scene-blendfog-p2",           "scene-blendfog-arb-persp",    "scene-blendfog-arb",
    "scene-blend-p2-persp",        "scene-blend-p2-smooth",       "scene-blend-p2-flat",
    "scene-blend-arb-persp",       "scene-blend-arb",             "scene-fog-p2-persp",
    "scene-fog-p2",                "scene-fog-p2-tex",            "scene-fog-arb-persp",
    "scene-fog-arb",               "scene-fog-flat",              "scene-idx-arb-persp",
    "scene-idx-arb",               "scene-idx-p2-256",            "scene-decal-p2-256",
    "scene-decal-arb",             "scene-decal-arb-flat",        "scene-shade-flat",
};
// clang-format on

/* The default set has to fit: rt_init() copies it into an RT_MAX_SCENES array. */
BR_STATIC_ASSERT(BR_ASIZE(rt_default_scenes) <= RT_MAX_SCENES, "the default fixture set does not fit in RT_MAX_SCENES");

/*
 * List the scenes a directory holds: every .gltf file in it, as the name a run
 * takes on the command line (the file name without its extension), sorted.
 *
 * A scene directory is the one place that says which reference scenes exist.
 * The ctest entries (tools/rendertest/CMakeLists.txt) and the census corpus
 * (contrib/census/run_corpus.sh) both derive the set from there - the latter
 * through this flag - rather than carrying a list that can disagree with it.
 */
static int rt_str_compare(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static int rt_list_scene_dir(const char *dir)
{
    int    count = 0;
    char **names = SDL_GlobDirectory(dir, "*.gltf", 0, &count);

    if(names == NULL) {
        fprintf(stderr, "Could not list %s: %s\n", dir, SDL_GetError());
        return 2;
    }

    /*
     * Sort after stripping the extension, so the order is by scene name and
     * matches the ctest list CMake derives from the same directory.
     * SDL_GlobDirectory() does not sort at all.
     */
    for(int i = 0; i < count; ++i) {
        char *dot = strrchr(names[i], '.');

        if(dot != NULL)
            *dot = '\0';
    }

    qsort(names, count, sizeof(names[0]), rt_str_compare);

    for(int i = 0; i < count; ++i)
        printf("%s\n", names[i]);

    SDL_free(names);

    return 0;
}

/* ------------------------------------------------------------------ */
/* The command line.                                                  */
/* ------------------------------------------------------------------ */

#define ARGDEF_DEVICE               301
#define ARGDEF_BPP                  302
#define ARGDEF_NO_DEPTH             303
#define ARGDEF_VULKAN               304
#define ARGDEF_WARMUP               305
#define ARGDEF_SCENE_DIR            306
#define ARGDEF_REFERENCE            307
#define ARGDEF_REFERENCE_DRIVER     308
#define ARGDEF_PPM_DIR              309
#define ARGDEF_BLESS                310
#define ARGDEF_ENV_WITNESS          311
#define ARGDEF_VK_WITNESS           312
#define ARGDEF_LIST                 313
#define ARGDEF_LIST_SCENE_DIR       314
#define ARGDEF_HELP                 315
#define ARGDEF_2D_WITNESS           316

#define ARGDEF_PM_WITNESS           317
#define ARGDEF_WF_WITNESS           318
#define ARGDEF_MIP_WITNESS          319
#define ARGDEF_MS_WITNESS           322
#define ARGDEF_PARALLAX_WITNESS     320
#define ARGDEF_MATERIAL_WITNESS     321
#define ARGDEF_BUMP_WITNESS         323
#define ARGDEF_TANGENT_WITNESS      324
#define ARGDEF_TANGENT_DATA_WITNESS 325

/* Laid out as a grid so the set reads as one list; held out of clang-format. */
// clang-format off
static const struct parg_option rt_argdefs[] = {
    {.name = "device",           .has_arg = PARG_REQARG, .flag = NULL, .val = ARGDEF_DEVICE          },
    {.name = "bpp",              .has_arg = PARG_REQARG, .flag = NULL, .val = ARGDEF_BPP             },
    {.name = "no-depth",         .has_arg = PARG_NOARG,  .flag = NULL, .val = ARGDEF_NO_DEPTH        },
    {.name = "vulkan",           .has_arg = PARG_NOARG,  .flag = NULL, .val = ARGDEF_VULKAN          },
    {.name = "warmup",           .has_arg = PARG_REQARG, .flag = NULL, .val = ARGDEF_WARMUP          },
    {.name = "scene-dir",        .has_arg = PARG_REQARG, .flag = NULL, .val = ARGDEF_SCENE_DIR       },
    {.name = "reference",        .has_arg = PARG_REQARG, .flag = NULL, .val = ARGDEF_REFERENCE       },
    {.name = "reference-driver", .has_arg = PARG_REQARG, .flag = NULL, .val = ARGDEF_REFERENCE_DRIVER},
    {.name = "ppm-dir",          .has_arg = PARG_REQARG, .flag = NULL, .val = ARGDEF_PPM_DIR         },
    {.name = "bless",            .has_arg = PARG_NOARG,  .flag = NULL, .val = ARGDEF_BLESS           },
    {.name = "env-witness",      .has_arg = PARG_NOARG,  .flag = NULL, .val = ARGDEF_ENV_WITNESS     },
    {.name = "2d-witness",       .has_arg = PARG_NOARG,  .flag = NULL, .val = ARGDEF_2D_WITNESS      },
    {.name = "pm-witness",       .has_arg = PARG_NOARG,  .flag = NULL, .val = ARGDEF_PM_WITNESS      },
    {.name = "wireframe-witness", .has_arg = PARG_NOARG, .flag = NULL, .val = ARGDEF_WF_WITNESS      },
    {.name = "mip-witness",      .has_arg = PARG_NOARG,  .flag = NULL, .val = ARGDEF_MIP_WITNESS     },
    {.name = "ms-witness",       .has_arg = PARG_NOARG,  .flag = NULL, .val = ARGDEF_MS_WITNESS      },
    {.name = "parallax-witness", .has_arg = PARG_NOARG,  .flag = NULL, .val = ARGDEF_PARALLAX_WITNESS},
    {.name = "bump-witness",     .has_arg = PARG_NOARG,  .flag = NULL, .val = ARGDEF_BUMP_WITNESS    },
    {.name = "tangent-witness",  .has_arg = PARG_NOARG,  .flag = NULL, .val = ARGDEF_TANGENT_WITNESS },
    {.name = "tangent-data-witness", .has_arg = PARG_NOARG, .flag = NULL, .val = ARGDEF_TANGENT_DATA_WITNESS},
    {.name = "material-witness", .has_arg = PARG_NOARG,  .flag = NULL, .val = ARGDEF_MATERIAL_WITNESS},
    {.name = "vk-witness",       .has_arg = PARG_NOARG,  .flag = NULL, .val = ARGDEF_VK_WITNESS      },
    {.name = "list",             .has_arg = PARG_NOARG,  .flag = NULL, .val = ARGDEF_LIST            },
    {.name = "list-scene-dir",   .has_arg = PARG_REQARG, .flag = NULL, .val = ARGDEF_LIST_SCENE_DIR  },
    {.name = "help",             .has_arg = PARG_NOARG,  .flag = NULL, .val = ARGDEF_HELP            },
    {.name = NULL,               .has_arg = 0,           .flag = NULL, .val = 0                       },
};
// clang-format on

typedef enum rt_parse {
    RT_PARSE_OK = 0,
    RT_PARSE_HELP,
    RT_PARSE_ERROR,
} rt_parse;

static rt_parse rt_parse_args(int argc, char *const *argv)
{
    struct parg_state ps;
    char            **opt_argv;
    int               optend, c;

    parg_init(&ps);

    /*
     * parg_reorder() permutes the array it is given to put the options first,
     * so it gets a copy and the caller's argv is left as it arrived. Nothing
     * here allocates, which is what lets it run before BrBegin().
     */
    opt_argv = alloca(sizeof(*opt_argv) * (size_t)(argc + 1));
    BrMemCpy(opt_argv, argv, (br_size_t)argc * sizeof(*opt_argv));
    opt_argv[argc] = NULL;

    if((optend = parg_reorder(argc, opt_argv, "l", rt_argdefs)) < 0)
        return RT_PARSE_ERROR;

    while((c = parg_getopt_long(&ps, optend, opt_argv, "l", rt_argdefs, NULL)) != -1) {
        switch(c) {

            case 'l':
            case ARGDEF_LIST:
                /*
                 * Whichever list option is given first wins, as it did when
                 * main() read them in order.
                 */
                if(rt_cfg_list_dir == NULL)
                    rt_cfg_list = 1;
                break;

            case ARGDEF_DEVICE:
                rt_cfg_device = ps.optarg;
                break;

            case ARGDEF_BPP:
                switch(BrAToI(ps.optarg)) {
                    case 8:
                        rt_cfg_pm_type = BR_PMT_INDEX_8;
                        break;
                    case 15:
                        rt_cfg_pm_type = BR_PMT_RGB_555;
                        break;
                    case 16:
                        rt_cfg_pm_type = BR_PMT_RGB_565;
                        break;
                    case 24:
                        rt_cfg_pm_type = BR_PMT_RGB_888;
                        break;
                    case 32:
                        rt_cfg_pm_type = BR_PMT_RGBA_8888;
                        break;
                    default:
                        fprintf(stderr, "--bpp takes 8, 15, 16, 24 or 32\n");
                        return RT_PARSE_ERROR;
                }

                rt_cfg_bpp_set = 1;
                break;

            case ARGDEF_NO_DEPTH:
                rt_cfg_no_depth = 1;
                break;

            case ARGDEF_VULKAN:
                rt_cfg_vulkan = 1;
                break;

            case ARGDEF_WARMUP:
                rt_cfg_warmup = BrAToI(ps.optarg);
                break;

            case ARGDEF_SCENE_DIR:
                rt_cfg_scene_dir = ps.optarg;
                break;

            case ARGDEF_REFERENCE:
                rt_cfg_reference = ps.optarg;
                break;

            case ARGDEF_REFERENCE_DRIVER:
                rt_cfg_ref_driver = ps.optarg;
                break;

            case ARGDEF_PPM_DIR:
                snprintf(rt_cfg_ppm_dir, sizeof(rt_cfg_ppm_dir), "%s", ps.optarg);
                break;

            case ARGDEF_BLESS:
                rt_cfg_bless = 1;
                break;

            case ARGDEF_ENV_WITNESS:
                rt_cfg_env_witness = 1;
                break;

            case ARGDEF_PM_WITNESS:
                rt_cfg_pm_witness = 1;
                break;

            case ARGDEF_WF_WITNESS:
                rt_cfg_wf_witness = 1;
                break;

            case ARGDEF_MS_WITNESS:
                rt_cfg_ms_witness = 1;
                break;

            case ARGDEF_MIP_WITNESS:
                rt_cfg_mip_witness = 1;
                break;

            case ARGDEF_PARALLAX_WITNESS:
                rt_cfg_parallax_witness = 1;
                break;

            case ARGDEF_BUMP_WITNESS:
                rt_cfg_bump_witness = 1;
                break;

            case ARGDEF_TANGENT_WITNESS:
                rt_cfg_tangent_witness = 1;
                break;

            case ARGDEF_TANGENT_DATA_WITNESS:
                rt_cfg_tangent_data_witness = 1;
                break;

            case ARGDEF_MATERIAL_WITNESS:
                rt_cfg_material_witness = 1;
                break;

            case ARGDEF_2D_WITNESS:
                rt_cfg_2d_witness = 1;
                break;

            case ARGDEF_VK_WITNESS:
                rt_cfg_vk_witness = 1;
                break;

            case ARGDEF_LIST_SCENE_DIR:
                if(!rt_cfg_list)
                    rt_cfg_list_dir = ps.optarg;
                break;

            case ARGDEF_HELP:
                return RT_PARSE_HELP;

            case '?':
            case ':':
            default:
                return RT_PARSE_ERROR;
        }
    }

    /*
     * Refuse rather than drop: a scene the run quietly leaves out is a fixture
     * with no result, and so nothing asserted about it at all.
     */
    for(int i = optend; i < argc; ++i) {
        if(rt_cfg_nscenes >= RT_MAX_SCENES) {
            fprintf(stderr, "More than RT_MAX_SCENES (%d) scenes named; raise it rather than run a short set\n", RT_MAX_SCENES);
            return RT_PARSE_ERROR;
        }

        rt_cfg_scenes[rt_cfg_nscenes++] = opt_argv[i];
    }

    return RT_PARSE_OK;
}

static void rt_usage(FILE *out, const char *argv0)
{
    fprintf(out,
            "Usage: %s [options] [scene ...]\n"
            "\n"
            "  --device <name>    glrend (default), glrend1x or softrend\n"
            "  --bpp <n>          colour buffer pixel type: 8, 15, 16, 24, 32\n"
            "                     (unset: the renderer's own; 8 is refused on a GL device)\n"
            "  --warmup <n>       frames to render before checksumming (default 2)\n"
            "  --no-depth         render with Z-sort and no depth buffer\n"
            "  --scene-dir <dir>  where the scenes live\n"
            "  --reference <file> reference file to compare against\n"
            "  --reference-driver <token>\n"
            "                     score against another driver's entries; --bless records\n"
            "                     this binary's own\n"
            "  --ppm-dir <dir>    write each frame as <dir>/<scene>.ppm\n"
            "  --bless            write the reference instead of comparing\n"
            "  --env-witness      run the environment-map orientation witness and exit\n"
            "  --mip-witness      run the mip-chain witness and exit\n"
            "  --ms-witness       run the multisample witness and exit\n"
            "  --2d-witness       run the Br2D immediate-path witness and exit\n"
            "  --parallax-witness\n"
            "                     run the parallax offset witness and exit\n"
            "  --bump-witness\n"
            "                     run the shading-normal witness and exit\n"
            "  --tangent-witness\n"
            "                     run the vertex-tangent welding witness and exit\n"
            "  --tangent-data-witness\n"
            "                     run the tangent import and round-trip witness and exit\n"
            "  --material-witness\n"
            "                     run the material round-trip witness and exit\n"
            "  --wireframe-witness\n"
            "                     run the wireframe witness and exit\n"
            "  --vulkan           use a vkrend front screen for --vk-witness, --parallax-witness, --bump-witness\n"
            "                     or either tangent witness\n"
            "  --vk-witness       run the vkrend witness and exit\n"
            "  -l, --list         list the scenes and exit\n"
            "  --list-scene-dir <dir>\n"
            "                     list the .gltf scenes in <dir> and exit\n"
            "  --help             display this message\n"
            "\n"
            "With no scene arguments the default fixture set is used. Every frame is 320x240,\n"
            "which is what the reference keys name. glrend can be forced onto llvmpipe with\n"
            "LIBGL_ALWAYS_SOFTWARE=true.\n",
            argv0);
}

int main(int argc, char **argv)
{
    rt_demo demo = {0};

    switch(rt_parse_args(argc, argv)) {
        case RT_PARSE_HELP:
            rt_usage(stdout, argv[0]);
            return 0;

        case RT_PARSE_ERROR:
            /*
             * The parse prints nothing, not even which option it refused; the
             * usage text is what says what was expected.
             */
            rt_usage(stderr, argv[0]);
            return 2;

        case RT_PARSE_OK:
            break;
    }

    /*
     * --list and --list-scene-dir are questions about the fixture set, not runs:
     * each prints and exits 0 before anything is loaded.
     */
    if(rt_cfg_list) {
        for(size_t k = 0; k < BR_ASIZE(rt_default_scenes); ++k)
            printf("%s\n", rt_default_scenes[k]);

        return 0;
    }

    if(rt_cfg_list_dir != NULL)
        return rt_list_scene_dir(rt_cfg_list_dir);

    if(rt_cfg_nscenes == 0) {
        for(size_t k = 0; k < BR_ASIZE(rt_default_scenes); ++k)
            rt_cfg_scenes[rt_cfg_nscenes++] = rt_default_scenes[k];
    }

    if(rt_cfg_vk_witness)
        rt_cfg_vulkan = 1;

    if(rt_cfg_vulkan && !rt_cfg_vk_witness && !rt_cfg_parallax_witness && !rt_cfg_bump_witness && !rt_cfg_ms_witness &&
       !rt_cfg_tangent_witness && !rt_cfg_tangent_data_witness) {
        fprintf(stderr,
                "--vulkan needs --vk-witness, --parallax-witness, --bump-witness or one of the tangent witnesses: the fixture corpus "
                "cannot run on a Vulkan front screen\n");
        return 2;
    }

    if(strcmp(rt_cfg_device, "glrend") != 0 && strcmp(rt_cfg_device, "glrend1x") != 0 && strcmp(rt_cfg_device, "softrend") != 0) {
        fprintf(stderr, "Unknown device: %s\n", rt_cfg_device);
        return 2;
    }

    if(strcmp(rt_cfg_device, "softrend") == 0) {
        if(rt_cfg_vulkan) {
            fprintf(stderr, "--vulkan requires a hardware front screen, not softrend's window\n");
            return 2;
        }
        /*
         * BR_PMT_MAX is "no type asked for"; the software renderer's own colour
         * buffer is INDEX_8, which is what every stored softrend entry is.
         */
        if(!rt_cfg_bpp_set)
            rt_cfg_pm_type = BR_PMT_INDEX_8;
    } else if(rt_cfg_bpp_set && rt_cfg_pm_type == BR_PMT_INDEX_8) {
        /*
         * BR_PMT_INDEX_8 is a GL_R8UI integer attachment and the scene shader
         * writes `out vec4', so it is not a colour buffer a GL device can
         * render a scene into; refuse it rather than let the driver reject the
         * type with something opaque. BR_PMT_MAX means none was asked for, and
         * leaves the driver's own type.
         */
        fprintf(stderr, "--bpp 8 is not a scene target on a GL device (an integer attachment cannot take the scene's vec4 output); "
                        "use 15, 16, 24 or 32\n");
        return 2;
    }

    BrBegin();

    if(rt_create_window(&demo) != BRE_OK) {
        BrEnd();
        return 1;
    }

    demo._screen->origin_x = (br_int_16)(demo._screen->width >> 1);
    demo._screen->origin_y = (br_int_16)(demo._screen->height >> 1);

    if(rt_resize_buffers(&demo) != BRE_OK) {
        BrLogError("RT", "Error allocating the colour and depth buffers.");
        BrEnd();
        return 1;
    }

    switch(demo.colour_buffer->type) {
        case BR_PMT_INDEX_8:
            demo.clear_colour = 0;
            break;
        case BR_PMT_RGB_555:
            demo.clear_colour = BR_COLOUR_RGB_555(0, 0, 0);
            break;
        case BR_PMT_RGB_565:
            demo.clear_colour = BR_COLOUR_RGB_565(0, 0, 0);
            break;
        default:
            demo.clear_colour = BR_COLOUR_RGBA(0, 0, 0, 255);
            break;
    }

    BrRendererBegin(demo.colour_buffer, NULL, NULL, rt_primitive_heap, sizeof(rt_primitive_heap));

    demo.order_table = BrZsOrderTableAllocate(1024, BR_ORDER_TABLE_LEAVE_BOUNDS | BR_ORDER_TABLE_BUCKET_SORT, BR_SORT_AVERAGE);
    demo.world       = BrActorAllocate(BR_ACTOR_NONE, NULL);
    BrZsActorOrderTableSet(demo.world, demo.order_table);

    /*
     * An init failure - a scene that will not load, or a reference that does not
     * fit - is a failed run, not a quiet one.
     */
    if(rt_app_init(&demo) != BRE_OK || rt_run(&demo) != 0)
        g_failed = 1;

    rt_app_fini(&demo);

    if(BrV1dbRendererQuery() != NULL)
        BrRendererEnd();

    BrPixelmapFree(demo.depth_buffer);
    BrPixelmapFree(demo.colour_buffer);
    BrPixelmapFree(demo._screen);
    BrActorFree(demo.world);
    BrEnd();

    return g_failed ? 1 : 0;
}
