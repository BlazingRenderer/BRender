/*
 * The bump-normal witness.
 *
 * The corpus compares frames to stored frames, and the parallax witness compares
 * the offset to a prediction. Neither says anything about the *shading* normal:
 * a frame rendered through a bump frame of the wrong handedness is simply a
 * different stored image, and two runs that are wrong in the same way agree.
 *
 * This predicts the shade instead. The scene is one flat quad with a constant
 * tangent-space normal in its bump map and a directional light at a known
 * direction, so with ambient and specular off the pixel is exactly
 *
 *     max(dot(normalize(frame * n_ts), L), 0) * 255
 *
 * where `frame` is the basis the quad's own mapping names and `n_ts` is the
 * decoded texel. Every term is read off the geometry, the map that is bound and
 * the light, never off a previous frame.
 *
 * The frame is the tangent-space convention, and the convention is what this
 * pins:
 *
 *     T = normalize(dP/du projected into the tangent plane)
 *     B = cross(N, T) * w,   w = sign(dot(cross(N, T), dP/dv))
 *
 * which is glTF 2.0's own definition of the bitangent. A normal map is a
 * direction in that *unit* frame, so nothing about the mapping's scale reaches
 * the shading normal: stretching or shearing the texture mapping a map was baked
 * against does not change the angle a texel perturbs the normal by. MikkTSpace
 * normalises both axes for the same reason, and Mikkelsen's 2020 JCGT paper
 * separates this scale-independent convention from the scale-dependent one whose
 * columns are the mapping's own UV gradients. The derivative frame a driver falls
 * back to is the scale-dependent one - its columns are dP/du and dP/dv, scaled -
 * which is exactly where the two conventions part company, and the anisotropic
 * and sheared cases are the ones that measure it.
 *
 * Seven cases, and the map is constant so filtering cannot blur the answer:
 *
 *   identity       the mapping's +U is world +X, w = +1, and the map carries N.
 *   mirrored-pair  the UVs are mirrored in U, so +U is world -X and w = -1. The
 *                  map carries the same physical normal written in that chart,
 *                  whose U component is negated because its +U axis is. The
 *                  world-space shade must equal the identity case's: a vertex
 *                  frame that forces w = +1 flips the bitangent and misses.
 *   mirrored-alone the UVs are mirrored but the map is not, so its prediction is
 *                  the mirror image of the identity case - a different number,
 *                  so the first two cannot be passed by accident.
 *   anisotropic    U is stretched 2:1 against V. dP/du halves in length and keeps
 *                  its direction, and T is normalised, so the frame is the
 *                  identity case's to the last bit and so is the shade: a 45
 *                  degree texel tilt stays 45 degrees. A frame built from the
 *                  mapping's gradients would halve the texel's x tilt instead of
 *                  the axis, and misses by tens of colour steps.
 *   sheared        V gains two U-steps per V-step, so the mapping's parametric
 *                  axes are 27 degrees apart rather than 90. T follows dP/du into
 *                  the shear, but B is cross(N, T) by definition and not dP/dv,
 *                  so B stays perpendicular to T and unit: the mapping's shear
 *                  moves where T points and changes nothing else about the frame.
 *                  A frame built from the gradients keeps dP/dv as its second
 *                  column, and its columns are then neither perpendicular nor of
 *                  equal length.
 *   degenerate     every UV is the same texel, so the mapping has no area: no +U,
 *                  no frame, and both the vertex tangent and the derivative frame
 *                  have to decline. The fallback is the unperturbed normal, the
 *                  whole quad has to show it, and nothing in the frame or the
 *                  shade may be a NaN - asserted on the numbers, because a NaN
 *                  comparison is false and would pass while leaving no trace.
 *   neutral        a texel of (128, 128, 255), which decodes to a fifth of a
 *                  degree off straight up: the map must change nothing, so the
 *                  shade is the unperturbed normal's.
 *
 * A non-similarity material chain (a sheared bump_map_transform) is deliberately
 * not a case here. The vertex tangent is the surface-UV frame and the sampled
 * bump normal is the bump-UV frame; they only coincide for a similarity, and
 * making them differ is issue #92, not a shading-frame defect. See the commit
 * body.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <brender.h>
#include <brddi.h>

#include "rt_demo.h"
#include "bumpwitness.h"

#define BW_SIZE      256
#define BW_MAP       64
#define BW_QUAD      BR_SCALAR(2.0) /* half-width of the quad, world units */
#define BW_CAM_DIST  BR_SCALAR(8.0)
#define BW_VIEW      BR_SCALAR(5.0) /* parallel camera extent, so the quad clears the edge */
#define BW_TOLERANCE 3              /* colour steps: GL's rounding and the 8-bit texel */

/*
 * Where the quad stops and the black background starts, in pixels: the parallel
 * camera covers BW_VIEW across BW_SIZE, and the quad covers 2 * BW_QUAD of it
 * centred. One pixel of slack, because that edge falls between pixels.
 */
#define BW_INTERIOR_MARGIN ((int)((0.5 * (double)BW_VIEW - (double)BW_QUAD) / (double)BW_VIEW * (double)BW_SIZE) + 1)

/* The constant texel a case's bump map stores. */
typedef enum bw_texel {
    BW_TEXEL_IDENTITY, /* the tilt the identity chart carries */
    BW_TEXEL_MIRRORED, /* the same physical tilt written in the mirrored chart */
    BW_TEXEL_NEUTRAL,  /* straight up: (128, 128, 255) */
} bw_texel;

/* What a case's shade is expected to be. */
typedef enum bw_expect {
    BW_EXPECT_MAP,        /* the texel put through the mapping's unit frame */
    BW_EXPECT_UNPERTURBED /* the face normal's own shade: the map changes nothing */
} bw_expect;

/*
 * The quad's texture mapping, in the quad's normalised co-ordinates u0, v0 that
 * run 0 to 1 across it:
 *
 *     u = u_of_u * u0 + u_of_v * v0 + u_offset
 *     v = v_of_u * u0 + v_of_v * v0 + v_offset
 *
 * The offsets translate the map and cannot reach a derivative, so a case can keep
 * its co-ordinates where it likes without touching the frame. The maps are
 * constant, so a co-ordinate outside [0, 1] samples the same texel whatever the
 * sampler's address mode.
 */
typedef struct bw_mapping {
    double u_of_u, u_of_v, u_offset;
    double v_of_u, v_of_v, v_offset;
} bw_mapping;

typedef struct bw_case {
    const char *name;
    bw_mapping  mapping;
    bw_texel    texel;
    bw_expect   expect;
} bw_case;

/*
 * The tangent-space normal the identity chart's map carries, as the three bytes a
 * texture stores: (210, 160, 200) decodes to (0.7203, 0.2838, 0.6330) after the
 * shader's 2 * c/255 - 1 and a normalise. Both x and y are large enough that the
 * U mirror (which negates x) and a forced +1 handedness (which negates y) each
 * move the shade by dozens of steps, far above the tolerance.
 *
 * The mirrored map is the same physical normal written in the mirrored chart.
 * For a constant texel the spatial mirror is invisible; what remains is the
 * negated U component, which is the whole content of the handedness case.
 */
static const br_uint_8 bw_normal_identity[3] = {210, 160, 200};

/*
 * Straight up, as near as three bytes reach: 2 * 128/255 - 1 is 0.0039 on both
 * axes, so the decoded normal is 0.22 degrees off the face normal and the shade
 * moves by under a colour step. That residue is why the neutral case's
 * expectation is the unperturbed shade and not the texel's.
 */
static const br_uint_8 bw_normal_neutral[3] = {128, 128, 255};

/*
 * The cases, in the order they are rendered and reported. Every mapping is
 * exact, so a rank-deficient one is exactly rank deficient and the frames that
 * are meant to be unit are unit to the bit, which is what lets each prediction
 * be compared to a shade and not to a band.
 */
static const bw_case bw_cases[] = {
    {"identity",       {1.0, 0.0, 0.0, 0.0, 1.0, 0.0},  BW_TEXEL_IDENTITY, BW_EXPECT_MAP        },
    {"mirrored-pair",  {-1.0, 0.0, 1.0, 0.0, 1.0, 0.0}, BW_TEXEL_MIRRORED, BW_EXPECT_MAP        },
    {"mirrored-alone", {-1.0, 0.0, 1.0, 0.0, 1.0, 0.0}, BW_TEXEL_IDENTITY, BW_EXPECT_MAP        },
    {"anisotropic",    {2.0, 0.0, 0.0, 0.0, 1.0, 0.0},  BW_TEXEL_IDENTITY, BW_EXPECT_MAP        },
    {"sheared",        {1.0, 0.0, 0.0, 2.0, 1.0, 0.0},  BW_TEXEL_IDENTITY, BW_EXPECT_MAP        },
    {"degenerate",     {0.0, 0.0, 0.5, 0.0, 0.0, 0.5},  BW_TEXEL_IDENTITY, BW_EXPECT_UNPERTURBED},
    {"neutral",        {1.0, 0.0, 0.0, 0.0, 1.0, 0.0},  BW_TEXEL_NEUTRAL,  BW_EXPECT_UNPERTURBED},
};

typedef struct bw_state {
    br_pixelmap *offscreen;
    br_pixelmap *depth;
    br_pixelmap *frame;
    br_pixelmap *colour_map;
    br_pixelmap *map_identity;
    br_pixelmap *map_mirrored;
    br_pixelmap *map_neutral;
    br_actor    *world;
    br_actor    *camera;
    br_actor    *actor;
    br_actor    *light;
    br_camera   *camera_data;
    br_material *material;
    br_model    *models[BR_ASIZE(bw_cases)];
    br_vector3   light_dir;
} bw_state;

/* 2 * c/255 - 1, normalised, exactly as the fragment shader decodes a texel. */
static void bw_decode(const br_uint_8 rgb[3], br_vector3 *out)
{
    out->v[0] = BR_SCALAR(2.0 * (double)rgb[0] / 255.0 - 1.0);
    out->v[1] = BR_SCALAR(2.0 * (double)rgb[1] / 255.0 - 1.0);
    out->v[2] = BR_SCALAR(2.0 * (double)rgb[2] / 255.0 - 1.0);
    BrVector3Normalise(out, out);
}

/* The three bytes the case's map stores. */
static void bw_texel_rgb(bw_texel texel, br_uint_8 rgb[3])
{
    switch(texel) {
        case BW_TEXEL_IDENTITY:
            memcpy(rgb, bw_normal_identity, 3);
            break;
        case BW_TEXEL_MIRRORED:
            rgb[0] = (br_uint_8)(255 - bw_normal_identity[0]);
            rgb[1] = bw_normal_identity[1];
            rgb[2] = bw_normal_identity[2];
            break;
        case BW_TEXEL_NEUTRAL:
            memcpy(rgb, bw_normal_neutral, 3);
            break;
    }
}

static br_pixelmap *bw_texel_map(const bw_state *st, bw_texel texel)
{
    switch(texel) {
        case BW_TEXEL_IDENTITY:
            return st->map_identity;
        case BW_TEXEL_MIRRORED:
            return st->map_mirrored;
        case BW_TEXEL_NEUTRAL:
            return st->map_neutral;
    }

    return NULL;
}

static br_pixelmap *bw_make_map(br_colour colour)
{
    br_pixelmap *pm = BrPixelmapAllocate(BR_PMT_RGBA_8888, BW_MAP, BW_MAP, NULL, BR_PMAF_NORMAL);

    if(pm == NULL)
        return NULL;

    for(br_int_32 ty = 0; ty < BW_MAP; ++ty)
        for(br_int_32 tx = 0; tx < BW_MAP; ++tx)
            BrPixelmapPixelSet(pm, tx, ty, colour);

    BrMapUpdate(pm, BR_MAPU_ALL);
    return pm;
}

/*
 * The light's view-space direction is row 2 of its transform: the engine takes
 * column 2 of view_to_this, which for a rotation and a camera whose rotation is
 * the identity is that row. The basis is built with row 2 = L so the direction
 * the shader uses is the one written here.
 */
static void bw_light_matrix(br_matrix34 *m, const br_vector3 *dir)
{
    br_vector3 l, helper, u, v;

    BrVector3Normalise(&l, dir);

    if(fabsf(BrScalarToFloat(l.v[2])) > 0.9f)
        BrVector3SetFloat(&helper, 1.0f, 0.0f, 0.0f);
    else
        BrVector3SetFloat(&helper, 0.0f, 0.0f, 1.0f);

    BrVector3Cross(&u, &helper, &l);
    BrVector3Normalise(&u, &u);
    BrVector3Cross(&v, &l, &u);

    m->m[0][0] = u.v[0];
    m->m[0][1] = u.v[1];
    m->m[0][2] = u.v[2];
    m->m[1][0] = v.v[0];
    m->m[1][1] = v.v[1];
    m->m[1][2] = v.v[2];
    m->m[2][0] = l.v[0];
    m->m[2][1] = l.v[1];
    m->m[2][2] = l.v[2];
    m->m[3][0] = BR_SCALAR(0.0);
    m->m[3][1] = BR_SCALAR(0.0);
    m->m[3][2] = BR_SCALAR(0.0);
}

/* BR_FALSE when the mapping's linear part has no area, so its UV axes name no direction. */
static br_boolean bw_mapping_has_area(const bw_mapping *m)
{
    return m->u_of_u * m->v_of_v != m->u_of_v * m->v_of_u ? BR_TRUE : BR_FALSE;
}

/* The UV a normalised quad co-ordinate maps to. */
static void bw_mapping_uv(const bw_mapping *m, double u0, double v0, double *u, double *v)
{
    *u = m->u_of_u * u0 + m->u_of_v * v0 + m->u_offset;
    *v = m->v_of_u * u0 + m->v_of_v * v0 + m->v_offset;
}

/*
 * dP/du and dP/dv from the mapping, in world units per UV unit: the quad's
 * vertices are a fixed function of u0 and v0, so inverting the mapping's linear
 * part is the whole of it. BR_FALSE when that part has no area and the mapping
 * therefore names no derivative at all.
 *
 * The shaders reach the same conclusion from their own epsilon on the UV
 * gradients, which is what makes the degenerate case's fallback agreement one
 * thing to check rather than two.
 */
static br_boolean bw_derivatives(const bw_mapping *m, br_vector3 *dpdu, br_vector3 *dpdv)
{
    double det  = m->u_of_u * m->v_of_v - m->u_of_v * m->v_of_u;
    double span = 2.0 * (double)BW_QUAD; /* p(u0, v0) = (span * u0, span * v0, 0), up to the quad's offset */

    if(!bw_mapping_has_area(m))
        return BR_FALSE;

    BrVector3Set(dpdu, BR_SCALAR(span * m->v_of_v / det), BR_SCALAR(-span * m->v_of_u / det), BR_SCALAR(0.0));
    BrVector3Set(dpdv, BR_SCALAR(-span * m->u_of_v / det), BR_SCALAR(span * m->u_of_u / det), BR_SCALAR(0.0));
    return BR_TRUE;
}

/*
 * A quad in the XY plane facing +Z, with the case's mapping in its UVs and the
 * tangent that mapping names: T is the normalised dP/du and w is the sign that
 * puts cross(N, T) on dP/dv's side, which is glTF's bitangent. A mapping with no
 * area names no +U, so those vertices claim no tangent at all and w is 0, which
 * is what both shaders' fallback is keyed on.
 */
static br_model *bw_build_model(br_material *material, const bw_case *c, const char *name)
{
    static const struct {
        br_scalar x, y;
    } corners[4] = {
        {-BW_QUAD, -BW_QUAD},
        {BW_QUAD,  -BW_QUAD},
        {BW_QUAD,  BW_QUAD },
        {-BW_QUAD, BW_QUAD },
    };
    br_vector3 n = BR_VECTOR3(0.0, 0.0, 1.0);
    br_vector3 dpdu, dpdv, t = BR_VECTOR3(0.0, 0.0, 0.0), cross_nt;
    br_scalar  w = BR_SCALAR(0.0);
    br_model  *model;

    if(bw_derivatives(&c->mapping, &dpdu, &dpdv)) {
        BrVector3Normalise(&t, &dpdu);
        BrVector3Cross(&cross_nt, &n, &t);
        w = BrVector3Dot(&cross_nt, &dpdv) < BR_SCALAR(0.0) ? BR_SCALAR(-1.0) : BR_SCALAR(1.0);
    }

    if((model = BrModelAllocate(name, 4, 2)) == NULL)
        return NULL;

    for(int i = 0; i < 4; ++i) {
        br_vertex *v  = &model->vertices[i];
        double     u0 = (double)(corners[i].x + BW_QUAD) / (2.0 * (double)BW_QUAD);
        double     v0 = (double)(corners[i].y + BW_QUAD) / (2.0 * (double)BW_QUAD);
        double     u, vv;

        bw_mapping_uv(&c->mapping, u0, v0, &u, &vv);

        BrVector3Set(&v->p, corners[i].x, corners[i].y, BR_SCALAR(0.0));
        v->map.v[0] = BR_SCALAR(u);
        v->map.v[1] = BR_SCALAR(vv);

        v->n.v[0] = BrScalarToFraction(BR_SCALAR(0.0));
        v->n.v[1] = BrScalarToFraction(BR_SCALAR(0.0));
        v->n.v[2] = BrScalarToFraction(BR_SCALAR(1.0));

        v->t.v[0] = BrScalarToFraction(t.v[0]);
        v->t.v[1] = BrScalarToFraction(t.v[1]);
        v->t.v[2] = BrScalarToFraction(t.v[2]);
        v->t.v[3] = BrScalarToFraction(w);
    }

    model->faces[0].vertices[0] = 0;
    model->faces[0].vertices[1] = 1;
    model->faces[0].vertices[2] = 2;
    model->faces[0].material    = material;

    model->faces[1].vertices[0] = 0;
    model->faces[1].vertices[1] = 2;
    model->faces[1].vertices[2] = 3;
    model->faces[1].material    = material;

    model->flags |= BR_MODF_CUSTOM_NORMALS | BR_MODF_CUSTOM_TANGENTS;
    BrModelUpdate(model, BR_MODU_ALL);
    return model;
}

static br_error bw_build(bw_state *st, br_pixelmap *screen)
{
    static char primitive_heap[256 * 1024];

    st->light_dir.v[0] = BR_SCALAR(0.3);
    st->light_dir.v[1] = BR_SCALAR(0.6);
    st->light_dir.v[2] = BR_SCALAR(0.7418);
    BrVector3Normalise(&st->light_dir, &st->light_dir);

    st->offscreen = BrPixelmapMatchTypedSized(screen, BR_PMMATCH_OFFSCREEN, BR_PMT_RGBA_8888, BW_SIZE, BW_SIZE);
    if(st->offscreen == NULL) {
        BrLogError("RT", "bump witness: could not match a %dx%d RGBA_8888 offscreen.", BW_SIZE, BW_SIZE);
        return BRE_FAIL;
    }
    st->offscreen->origin_x = st->offscreen->origin_y = (br_int_16)(BW_SIZE / 2);

    if((st->depth = BrPixelmapMatch(st->offscreen, BR_PMMATCH_DEPTH_16)) == NULL) {
        BrLogError("RT", "bump witness: could not match a depth buffer for the offscreen.");
        return BRE_FAIL;
    }

    BrRendererBegin(st->offscreen, NULL, NULL, primitive_heap, sizeof(primitive_heap));

    st->colour_map   = bw_make_map(BR_COLOUR_RGB(255, 255, 255));
    st->map_identity = bw_make_map(BR_COLOUR_RGBA(bw_normal_identity[0], bw_normal_identity[1], bw_normal_identity[2], 0));
    st->map_mirrored = bw_make_map(BR_COLOUR_RGBA(255 - bw_normal_identity[0], bw_normal_identity[1], bw_normal_identity[2], 0));
    st->map_neutral  = bw_make_map(BR_COLOUR_RGBA(bw_normal_neutral[0], bw_normal_neutral[1], bw_normal_neutral[2], 0));
    if(st->colour_map == NULL || st->map_identity == NULL || st->map_mirrored == NULL || st->map_neutral == NULL) {
        BrLogError("RT", "bump witness: could not allocate a map.");
        return BRE_FAIL;
    }

    st->material = BrMaterialAllocate("rendertest-bump-witness");
    if(st->material == NULL) {
        BrLogError("RT", "bump witness: could not allocate the material.");
        return BRE_FAIL;
    }

    st->material->colour     = BR_COLOUR_RGB(255, 255, 255);
    st->material->opacity    = 255;
    st->material->ka         = BR_SCALAR(0.0);
    st->material->kd         = BR_SCALAR(1.0);
    st->material->ks         = BR_SCALAR(0.0);
    st->material->power      = BR_SCALAR(20.0);
    st->material->colour_map = st->colour_map;
    st->material->bump_map   = st->map_identity;
    st->material->bump_scale = BR_SCALAR(1.0);
    st->material->bump_depth = 0;
    st->material->flags |= BR_MATF_LIGHT | BR_MATF_SMOOTH;
    st->material->mode = (st->material->mode & ~BR_MATM_SHADING_MODE_MASK) | BR_MATM_SHADING_MODE_PHONG;
    BrMatrix23Identity(&st->material->map_transform);
    BrMatrix23Identity(&st->material->bump_map_transform);
    BrMaterialUpdate(st->material, BR_MATU_ALL);

    for(br_size_t i = 0; i < BR_ASIZE(bw_cases); ++i) {
        char name[64];

        snprintf(name, sizeof(name), "rendertest-bump-witness-%s", bw_cases[i].name);

        if((st->models[i] = bw_build_model(st->material, &bw_cases[i], name)) == NULL) {
            BrLogError("RT", "bump witness: could not build the %s model.", bw_cases[i].name);
            return BRE_FAIL;
        }
    }

    st->world               = BrActorAllocate(BR_ACTOR_NONE, NULL);
    st->camera              = BrActorAdd(st->world, BrActorAllocate(BR_ACTOR_CAMERA, NULL));
    st->camera->t.type      = BR_TRANSFORM_MATRIX34;
    st->camera_data         = st->camera->type_data;
    st->camera_data->type   = BR_CAMERA_PARALLEL;
    st->camera_data->width  = BW_VIEW;
    st->camera_data->height = BW_VIEW;
    st->camera_data->aspect = BR_SCALAR(1.0);
    BrMatrix34Identity(&st->camera->t.t.mat);
    st->camera->t.t.mat.m[3][2] = BW_CAM_DIST;

    st->light = BrActorAdd(st->world, BrActorAllocate(BR_ACTOR_LIGHT, NULL));
    {
        br_light *l   = st->light->type_data;
        l->identifier = "rendertest-bump-light";
        l->type       = BR_LIGHT_DIRECT;
        l->colour     = BR_COLOUR_RGB(255, 255, 255);
        /* intensity = 1, so the shader's direction stays unit length */
        l->attenuation_c = BR_SCALAR(1.0);
    }
    st->light->t.type = BR_TRANSFORM_MATRIX34;
    bw_light_matrix(&st->light->t.t.mat, &st->light_dir);
    BrLightEnable(st->light);

    st->actor         = BrActorAdd(st->world, BrActorAllocate(BR_ACTOR_MODEL, NULL));
    st->actor->t.type = BR_TRANSFORM_IDENTITY;
    st->actor->model  = st->models[0];

    return BRE_OK;
}

/*
 * The world-space shading normal the case's mapping and texel name, and the shade
 * the light then predicts from it. The frame is the convention's: t is dP/du
 * projected into the tangent plane and normalised, b is cross(n, t) times the
 * sign that puts b on dP/dv's side, and n is the face normal. All of it is
 * derived from the mapping and the quad's own corners, never from what was
 * written into br_vertex::t, so the supplied tangent is tested rather than
 * echoed.
 *
 * BR_FALSE when a case asks for a texel to be put through a mapping that has no
 * area. The degenerate case asks for the unperturbed shade instead, so that is a
 * broken table rather than a property of a mapping.
 */
static br_boolean bw_predict(const bw_state *st, const bw_case *c, br_vector3 *world, double *shade)
{
    br_vector3 n = BR_VECTOR3(0.0, 0.0, 1.0);
    br_vector3 dpdu, dpdv, t, cross_nt, b, nts, sum, tmp;
    br_scalar  w;
    double     dot;

    if(c->expect == BW_EXPECT_UNPERTURBED) {
        /*
         * The face normal on its own. The neutral texel decodes to within a
         * quarter of a degree of it, and a mapping with no area has no frame to
         * put a texel through at all, so both of those cases ask for this number
         * rather than for one taken through a frame.
         */
        BrVector3Copy(world, &n);
    } else {
        br_uint_8 rgb[3];

        if(!bw_derivatives(&c->mapping, &dpdu, &dpdv))
            return BR_FALSE;

        bw_texel_rgb(c->texel, rgb);
        bw_decode(rgb, &nts);

        BrVector3Scale(&tmp, &n, BrVector3Dot(&dpdu, &n));
        BrVector3Sub(&t, &dpdu, &tmp);
        BrVector3Normalise(&t, &t);

        BrVector3Cross(&cross_nt, &n, &t);
        w = BrVector3Dot(&cross_nt, &dpdv) < BR_SCALAR(0.0) ? BR_SCALAR(-1.0) : BR_SCALAR(1.0);

        BrVector3Scale(&b, &cross_nt, w);
        BrVector3Scale(&sum, &t, nts.v[0]);
        BrVector3Scale(&tmp, &b, nts.v[1]);
        BrVector3Add(&sum, &sum, &tmp);
        BrVector3Scale(&tmp, &n, nts.v[2]);
        BrVector3Add(&sum, &sum, &tmp);
        BrVector3Normalise(world, &sum);
    }

    dot = BrScalarToFloat(BrVector3Dot(world, &st->light_dir));

    if(dot < 0.0)
        dot = 0.0;
    if(dot > 1.0)
        dot = 1.0;

    *shade = dot * 255.0;
    return BR_TRUE;
}

static br_error bw_render(bw_state *st, br_model *model, br_pixelmap *bump_map)
{
    br_rectangle whole = {.x = -st->offscreen->origin_x, .y = -st->offscreen->origin_y, .w = BW_SIZE, .h = BW_SIZE};
    br_point     dst   = {0, 0};
    br_rectangle src   = whole;

    st->actor->model       = model;
    st->material->bump_map = bump_map;
    BrMaterialUpdate(st->material, BR_MATU_ALL);

    if(DevicePixelmapRectangleFill(st->offscreen, &whole, BR_COLOUR_RGB(0, 0, 0)) != BRE_OK)
        return BRE_FAIL;

    BrPixelmapFill(st->depth, 0xffffffff);
    BrZbSceneRender(st->world, st->camera, st->offscreen, st->depth);

    return DevicePixelmapRectangleCopyFrom((br_device_pixelmap *)st->offscreen, &dst, (br_device_pixelmap *)st->frame, &src) == BRE_OK
               ? BRE_OK
               : BRE_FAIL;
}

/* The green channel: the shade is grey, so any channel is the diffuse term. */
static int bw_probe(bw_state *st)
{
    return (int)BR_GRN(BrPixelmapPixelGet(st->frame, BW_SIZE / 2, BW_SIZE / 2));
}

static br_boolean bw_coverage(bw_state *st)
{
    for(br_int_32 y = 0; y < BW_SIZE; ++y)
        for(br_int_32 x = 0; x < BW_SIZE; ++x) {
            br_colour c = BrPixelmapPixelGet(st->frame, x, y);

            if(BR_RED(c) || BR_GRN(c) || BR_BLU(c))
                return BR_TRUE;
        }

    return BR_FALSE;
}

/*
 * The whole quad must show one value where its mapping has no area: there is no
 * frame to build, so every fragment takes the same fallback. This is where a NaN
 * normal shows itself - the fragments that met it are not the centre probe's -
 * and it is a comparison on the value, because a NaN leaves nothing in a log.
 */
static int bw_uniform_interior(bw_state *st, double predicted, const char *name)
{
    for(br_int_32 y = BW_INTERIOR_MARGIN; y < BW_SIZE - BW_INTERIOR_MARGIN; ++y)
        for(br_int_32 x = BW_INTERIOR_MARGIN; x < BW_SIZE - BW_INTERIOR_MARGIN; ++x) {
            int measured = (int)BR_GRN(BrPixelmapPixelGet(st->frame, x, y));

            if(fabs((double)measured - predicted) > BW_TOLERANCE) {
                BrLogError("RT", "bump witness: %s: pixel (%d, %d) reads %d but the unperturbed shade predicts %.2f (tolerance %d).", name,
                           x, y, measured, predicted, BW_TOLERANCE);
                return 1;
            }
        }

    return 0;
}

static int bw_run(bw_state *st)
{
    int failures = 0;

    for(br_size_t i = 0; i < BR_ASIZE(bw_cases); ++i) {
        const bw_case *c = &bw_cases[i];
        br_vector3     world;
        double         predicted;
        int            measured;

        if(!bw_predict(st, c, &world, &predicted)) {
            BrLogError("RT", "bump witness: %s: the mapping names no frame to put a texel through.", c->name);
            failures++;
            continue;
        }

        /*
         * A NaN would pass the comparison below, since every comparison with one
         * is false, so it is a failure of its own rather than a tolerance.
         */
        if(!isfinite(predicted) || !isfinite(BrScalarToFloat(world.v[0])) || !isfinite(BrScalarToFloat(world.v[1])) ||
           !isfinite(BrScalarToFloat(world.v[2]))) {
            BrLogError("RT", "bump witness: %s: the frame or the shade it predicts is not a number.", c->name);
            failures++;
            continue;
        }

        if(bw_render(st, st->models[i], bw_texel_map(st, c->texel)) != BRE_OK) {
            BrLogError("RT", "bump witness: %s: could not render.", c->name);
            return failures + 1;
        }

        if(!bw_coverage(st)) {
            BrLogError("RT", "bump witness: %s: the scene drew nothing.", c->name);
            failures++;
            continue;
        }

        measured = bw_probe(st);
        BrLogInfo("RT", "bump witness: %-14s predicted normal (%+.3f, %+.3f, %+.3f), measured shade %3d, predicted %6.2f.", c->name,
                  BrScalarToFloat(world.v[0]), BrScalarToFloat(world.v[1]), BrScalarToFloat(world.v[2]), measured, predicted);

        if(fabs((double)measured - predicted) > BW_TOLERANCE) {
            BrLogError("RT", "bump witness: %s: measured shade %d but the geometry predicts %.2f (tolerance %d).", c->name, measured,
                       predicted, BW_TOLERANCE);
            failures++;
        }

        if(!bw_mapping_has_area(&c->mapping))
            failures += bw_uniform_interior(st, predicted, c->name);
    }

    return failures;
}

br_error rt_bump_witness_run(rt_demo *demo, const char *device)
{
    bw_state state = {0};
    br_error r     = BRE_FAIL;
    int      failures;

    if(strcmp(device, "glrend") != 0 && strcmp(device, "vkrend") != 0) {
        BrLogError("RT", "bump witness: %s has no shader that applies a tangent-space normal.", device);
        return BRE_FAIL;
    }

    if(bw_build(&state, demo->_screen) != BRE_OK) {
        BrLogError("RT", "bump witness: could not build the scene.");
        goto out;
    }

    state.frame = BrPixelmapAllocate(BR_PMT_RGBA_8888, BW_SIZE, BW_SIZE, NULL, BR_PMAF_NORMAL);
    if(state.frame == NULL)
        goto out;
    state.frame->origin_x = state.frame->origin_y = 0;

    failures = bw_run(&state);

    if(failures == 0)
        BrLogInfo("RT", "bump witness passed on %s (shading normal against the geometry's prediction).", device);

    r = failures == 0 ? BRE_OK : BRE_FAIL;

out:
    if(state.light != NULL)
        BrLightDisable(state.light);
    BrRendererEnd();

    if(state.frame != NULL)
        BrPixelmapFree(state.frame);
    if(state.colour_map != NULL)
        BrPixelmapFree(state.colour_map);
    if(state.map_identity != NULL)
        BrPixelmapFree(state.map_identity);
    if(state.map_mirrored != NULL)
        BrPixelmapFree(state.map_mirrored);
    if(state.map_neutral != NULL)
        BrPixelmapFree(state.map_neutral);
    if(state.depth != NULL)
        BrPixelmapFree(state.depth);
    if(state.offscreen != NULL)
        BrPixelmapFree(state.offscreen);
    if(state.material != NULL)
        BrMaterialFree(state.material);
    for(br_size_t i = 0; i < BR_ASIZE(state.models); ++i)
        if(state.models[i] != NULL)
            BrModelFree(state.models[i]);
    if(state.world != NULL)
        BrActorFree(state.world);

    return r;
}
