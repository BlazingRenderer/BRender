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
 * Three cases then ask the *vertex* frame questions the mapping's own frame
 * cannot answer: see "The vertex frame" below for the case list and what each
 * predicts.
 *
 * The last group composes the material's map chain into that frame, which is what a
 * non-similarity bump_map_transform needs: a texel is a direction in the co-ordinate
 * the bump map is sampled at, and the vertex's tangent describes the model's. See
 * "The material's map chain" below for the five chains and what each predicts.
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
    BW_TEXEL_TWISTED,  /* almost entirely along +X, for the twisted patch: (215, 140, 130) */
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
 * Two fifths of a turn from the face normal, almost all of it along +X: 2 * c/255 - 1 is
 * (0.686, 0.098, 0.020) and the normalise leaves (0.990, 0.141, 0.029) after the 8-bit
 * rounding. A texel this close to the tangent axis is what makes the twisted patch's case
 * sensitive to the *direction* the frame's first column ends up with, and not only to its
 * length: on that patch the interpolated tangent is 16 degrees out of the tangent plane, and
 * a frame built from it without the projection moves the shade by ninety steps.
 */
static const br_uint_8 bw_normal_twisted[3] = {215, 140, 130};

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
    br_pixelmap *map_twisted;
    br_actor    *world;
    br_actor    *camera;
    br_actor    *actor;
    br_actor    *light;
    br_camera   *camera_data;
    br_material *material;
    br_model    *models[BR_ASIZE(bw_cases)];
    br_model    *model_twist;
    br_model    *model_degenerate;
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
        case BW_TEXEL_TWISTED:
            memcpy(rgb, bw_normal_twisted, 3);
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
        case BW_TEXEL_TWISTED:
            return st->map_twisted;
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

/*
 * The vertex frame
 *
 * The cases above supply the frame the mapping names, so the vertex path and the mapping's
 * fallback frame there hold the same three directions and only the shader's choice between them
 * can be measured. These three ask the vertex frame what the mapping cannot answer:
 *
 *   mirrored-actor  the witness's own identity quad under diag(-1, 1, 1). A mirror reverses the
 *                   winding and, because cross(A*N, A*T) is det(A) times the image of
 *                   cross(N, T), the bitangent's side with it. A w carried across the transform
 *                   unchanged puts the bitangent on the wrong side and the shade is the mirror
 *                   image of the right one - 21 where the mirrored frame predicts 108.
 *   twisted-patch   four corners of p(u, v) = (2u, 2v, 3.5 - 2.5uv - 2v^2), whose frame the
 *                   mapping names and which differs from corner to corner. A fragment between
 *                   them interpolates the corners' tangents and normals, and the interpolated
 *                   pair is not perpendicular: what the interpolated tangent carries along the
 *                   interpolated normal skews the frame. The prediction is taken at the probe's
 *                   own barycentric position in the triangle that covers it, through the tangent
 *                   projected into the tangent plane. Every case in the table above is flat, and
 *                   every vertex of a flat quad carries one frame, so the projection is a no-op
 *                   there, which bw_flat_skew_check() states as a number.
 *   vertex-frame    a quad whose mapping has no area at all and whose vertices supply the frame
 *                   (1, 0, 0) with w = +1. The mapping cannot give the shader a frame, so the
 *                   vertex's is the only one there is: without it the normal is left unperturbed
 *                   and the shade is 189 rather than the frame's 218.
 *
 * All three predict from the geometry, as the cases above do, and none of them needs a stored
 * frame.
 */

/* One corner of a quad: what the model holds for it, and what the vertex claims. */
typedef struct bw_corner {
    double p[3];  /* position, world units */
    double uv[2]; /* mapping co-ordinate */
    double n[3];  /* the vertex's shading normal, unit length */
    double t[3];  /* the vertex's tangent, unit length */
    double w;     /* the sign of its bitangent, +1 or -1 */
} bw_corner;

/* A quad from four explicit corners, wound (0, 1, 2) and (0, 2, 3). */
static br_model *bw_build_corners(br_material *material, const char *name, const bw_corner corners[4])
{
    br_model *model = BrModelAllocate(name, 4, 2);

    if(model == NULL)
        return NULL;

    for(int i = 0; i < 4; ++i) {
        br_vertex *v = &model->vertices[i];

        BrVector3SetFloat(&v->p, (float)corners[i].p[0], (float)corners[i].p[1], (float)corners[i].p[2]);
        v->map.v[0] = BR_SCALAR(corners[i].uv[0]);
        v->map.v[1] = BR_SCALAR(corners[i].uv[1]);
        v->n.v[0]   = BrScalarToFraction(BR_SCALAR(corners[i].n[0]));
        v->n.v[1]   = BrScalarToFraction(BR_SCALAR(corners[i].n[1]));
        v->n.v[2]   = BrScalarToFraction(BR_SCALAR(corners[i].n[2]));
        v->t.v[0]   = BrScalarToFraction(BR_SCALAR(corners[i].t[0]));
        v->t.v[1]   = BrScalarToFraction(BR_SCALAR(corners[i].t[1]));
        v->t.v[2]   = BrScalarToFraction(BR_SCALAR(corners[i].t[2]));
        v->t.v[3]   = BrScalarToFraction(BR_SCALAR(corners[i].w));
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

/*
 * The twisted patch. Its frame is the mapping's own - the tangent is dP/du and the bitangent's
 * side is whichever side dP/dv falls on - so what the case measures is the interpolation between
 * four frames that genuinely differ, not a frame that was written down.
 */
#define BW_TWIST_SPAN 2.0    /* half-width in u and v, world units */
#define BW_TWIST_Z0   3.5    /* height at the centre */
#define BW_TWIST_ZUV  (-2.5) /* the u*v term: the twist */
#define BW_TWIST_ZVV  (-2.0) /* the v*v term: the bend */
#define BW_TWIST_DX   64     /* probe column, pixels right of the frame centre */

static void bw_twist_corner(int i, bw_corner *out)
{
    static const double us[4] = {-1.0, 1.0, 1.0, -1.0};
    static const double vs[4] = {-1.0, -1.0, 1.0, 1.0};
    const double        u = us[i], v = vs[i];
    const double        dpdu[3] = {BW_TWIST_SPAN, 0.0, BW_TWIST_ZUV * v};
    const double        dpdv[3] = {0.0, BW_TWIST_SPAN, BW_TWIST_ZUV * u + 2.0 * BW_TWIST_ZVV * v};
    double              cross[3];
    double              length;

    out->p[0]  = BW_TWIST_SPAN * u;
    out->p[1]  = BW_TWIST_SPAN * v;
    out->p[2]  = BW_TWIST_Z0 + BW_TWIST_ZUV * u * v + BW_TWIST_ZVV * v * v;
    out->uv[0] = u;
    out->uv[1] = v;

    /* n is the surface normal and t the mapping's +u direction, both unit length. */
    cross[0] = dpdu[1] * dpdv[2] - dpdu[2] * dpdv[1];
    cross[1] = dpdu[2] * dpdv[0] - dpdu[0] * dpdv[2];
    cross[2] = dpdu[0] * dpdv[1] - dpdu[1] * dpdv[0];
    length   = sqrt(cross[0] * cross[0] + cross[1] * cross[1] + cross[2] * cross[2]);
    for(int k = 0; k < 3; ++k)
        out->n[k] = cross[k] / length;

    length = sqrt(dpdu[0] * dpdu[0] + dpdu[1] * dpdu[1] + dpdu[2] * dpdu[2]);
    for(int k = 0; k < 3; ++k)
        out->t[k] = dpdu[k] / length;

    /* The bitangent's side: cross(n, t) has to fall on dP/dv's side, as in bw_build_model(). */
    cross[0] = out->n[1] * out->t[2] - out->n[2] * out->t[1];
    cross[1] = out->n[2] * out->t[0] - out->n[0] * out->t[2];
    cross[2] = out->n[0] * out->t[1] - out->n[1] * out->t[0];
    out->w   = cross[0] * dpdv[0] + cross[1] * dpdv[1] + cross[2] * dpdv[2] < 0.0 ? -1.0 : 1.0;
}

static br_model *bw_build_patch(br_material *material, const char *name)
{
    bw_corner corners[4];

    for(int i = 0; i < 4; ++i)
        bw_twist_corner(i, &corners[i]);

    return bw_build_corners(material, name, corners);
}

/*
 * The degenerate-UV quad: a mapping with no area, so nothing in it names a direction, and a frame
 * on every vertex that does. The tangent is +X and w is +1, so the bitangent is +Y and the texel
 * is put through the world axes themselves.
 */
static br_model *bw_build_degenerate(br_material *material, const char *name)
{
    static const double xy[4][2] = {
        {-1, -1},
        {1,  -1},
        {1,  1 },
        {-1, 1 }
    };
    bw_corner corners[4];

    for(int i = 0; i < 4; ++i) {
        corners[i].p[0]  = (double)BW_QUAD * xy[i][0];
        corners[i].p[1]  = (double)BW_QUAD * xy[i][1];
        corners[i].p[2]  = 0.0;
        corners[i].uv[0] = 0.5;
        corners[i].uv[1] = 0.5;
        corners[i].n[0]  = 0.0;
        corners[i].n[1]  = 0.0;
        corners[i].n[2]  = 1.0;
        corners[i].t[0]  = 1.0;
        corners[i].t[1]  = 0.0;
        corners[i].t[2]  = 0.0;
        corners[i].w     = 1.0;
    }

    return bw_build_corners(material, name, corners);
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
    st->map_twisted  = bw_make_map(BR_COLOUR_RGBA(bw_normal_twisted[0], bw_normal_twisted[1], bw_normal_twisted[2], 0));
    if(st->colour_map == NULL || st->map_identity == NULL || st->map_mirrored == NULL || st->map_neutral == NULL || st->map_twisted == NULL) {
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

    if((st->model_twist = bw_build_patch(st->material, "rendertest-bump-witness-twist")) == NULL ||
       (st->model_degenerate = bw_build_degenerate(st->material, "rendertest-bump-witness-vertex-frame")) == NULL) {
        BrLogError("RT", "bump witness: could not build the vertex-frame models.");
        return BRE_FAIL;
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
static int bw_probe_at(bw_state *st, int x, int y)
{
    return (int)BR_GRN(BrPixelmapPixelGet(st->frame, x, y));
}

static int bw_probe(bw_state *st)
{
    return bw_probe_at(st, BW_SIZE / 2, BW_SIZE / 2);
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

/*
 * The shading normal a frame and a texel name: the texel's three components in the frame t, b,
 * n, normalised. The frame is passed in by column so a case can hand it a frame it mirrored,
 * interpolated or composed itself.
 */
static void bw_frame_normal(const double t[3], const double b[3], const double n[3], const br_uint_8 rgb[3], br_vector3 *out)
{
    br_vector3 ts, normal, sum, term;

    bw_decode(rgb, &ts);
    BrVector3SetFloat(&normal, (float)n[0], (float)n[1], (float)n[2]);

    BrVector3SetFloat(&sum, (float)t[0], (float)t[1], (float)t[2]);
    BrVector3Scale(&sum, &sum, ts.v[0]);
    BrVector3SetFloat(&term, (float)b[0], (float)b[1], (float)b[2]);
    BrVector3Scale(&term, &term, ts.v[1]);
    BrVector3Add(&sum, &sum, &term);
    BrVector3Scale(&term, &normal, ts.v[2]);
    BrVector3Add(&sum, &sum, &term);
    BrVector3Normalise(out, &sum);
}

/*
 * The shade that normal predicts against the case's directional light, on the same scale as
 * an 8-bit channel. The frame is by column, as bw_frame_normal() takes it.
 */
static double bw_frame_shade(const bw_state *st, const double t[3], const double b[3], const double n[3], const br_uint_8 rgb[3])
{
    br_vector3 normal;
    double     dot;

    bw_frame_normal(t, b, n, rgb, &normal);

    dot = BrScalarToFloat(BrVector3Dot(&normal, &st->light_dir));
    if(dot < 0.0)
        dot = 0.0;
    if(dot > 1.0)
        dot = 1.0;

    return dot * 255.0;
}

/* The angle between a shading normal and the face normal, in degrees. */
static double bw_tilt_degrees(const br_vector3 *normal, const br_vector3 *n)
{
    double dot = BrScalarToFloat(BrVector3Dot(normal, n));

    if(dot > 1.0)
        dot = 1.0;
    if(dot < -1.0)
        dot = -1.0;

    return acos(dot) * 180.0 / 3.14159265358979323846;
}

/*
 * The mirrored actor. The quad is the identity case's own - the model bw_cases[0] builds, whose
 * mapping names t = +X against n = +Z with w = +1 - drawn under diag(-1, 1, 1).
 *
 * The prediction mirrors the frame column for column, which is what the shader has to
 * reconstruct: t and b are directions in the surface and take the transform, n takes the normal
 * matrix (the same matrix here, the mirror being its own inverse), and b is w * cross(n, t) with
 * w negated because cross(A*N, A*T) is det(A) times the image of cross(N, T) and det(A) is -1.
 * The witness's material is made two-sided for this case first: a mirror reverses the winding, and
 * a one-sided material would cull the quad rather than shade it.
 */
static int bw_mirror_case(bw_state *st)
{
    const bw_mapping *mapping = &bw_cases[0].mapping; /* the identity chart, the surface models[0] draws */
    br_matrix34       mirror;
    br_vector3        dpdu, dpdv, n = BR_VECTOR3(0.0, 0.0, 1.0), t, b, term;
    double            t_local[3], b_local[3], n_local[3];
    double            tm[3], bm[3], nm[3], b_unflipped[3];
    double            predicted, unflipped;
    int               measured;

    /* The chart's own frame: the mapping's +U direction, and the side dP/dv falls on. */
    if(!bw_derivatives(mapping, &dpdu, &dpdv)) {
        BrLogError("RT", "bump witness: mirrored-actor: the case it mirrors names no frame.");
        return 1;
    }

    BrVector3Scale(&term, &n, BrVector3Dot(&dpdu, &n));
    BrVector3Sub(&t, &dpdu, &term);
    BrVector3Normalise(&t, &t);
    BrVector3Cross(&b, &n, &t);
    BrVector3Scale(&b, &b, BrVector3Dot(&b, &dpdv) < BR_SCALAR(0.0) ? BR_SCALAR(-1.0) : BR_SCALAR(1.0));

    for(int i = 0; i < 3; ++i) {
        t_local[i] = BrScalarToFloat(t.v[i]);
        b_local[i] = BrScalarToFloat(b.v[i]);
        n_local[i] = BrScalarToFloat(n.v[i]);
    }

    BrMatrix34Identity(&mirror);
    mirror.m[0][0] = BR_SCALAR(-1.0);

    /* The mirror is a sign flip on x for every column of the frame. */
    for(int i = 0; i < 3; ++i) {
        tm[i] = mirror.m[0][i] == BR_SCALAR(0.0) ? t_local[i] : -t_local[i];
        bm[i] = mirror.m[0][i] == BR_SCALAR(0.0) ? b_local[i] : -b_local[i];
        nm[i] = mirror.m[0][i] == BR_SCALAR(0.0) ? n_local[i] : -n_local[i];

        /* The same frame with w carried across the transform unchanged: the bitangent other side. */
        b_unflipped[i] = -bm[i];
    }

    predicted = bw_frame_shade(st, tm, bm, nm, bw_normal_identity);
    unflipped = bw_frame_shade(st, tm, b_unflipped, nm, bw_normal_identity);

    if(fabs(predicted - unflipped) <= (double)BW_TOLERANCE) {
        BrLogError("RT",
                   "bump witness: mirrored-actor: the mirrored frame predicts %.2f and the unflipped one %.2f, so the case cannot "
                   "see the handedness.",
                   predicted, unflipped);
        return 1;
    }

    st->actor->t.type  = BR_TRANSFORM_MATRIX34;
    st->actor->t.t.mat = mirror;
    st->material->flags |= BR_MATF_TWO_SIDED;
    if(bw_render(st, st->models[0], st->map_identity) != BRE_OK) {
        BrLogError("RT", "bump witness: mirrored-actor: could not render.");
        st->material->flags &= ~BR_MATF_TWO_SIDED;
        st->actor->t.type = BR_TRANSFORM_IDENTITY;
        return 1;
    }
    st->material->flags &= ~BR_MATF_TWO_SIDED;
    st->actor->t.type = BR_TRANSFORM_IDENTITY;

    if(!bw_coverage(st)) {
        BrLogError("RT", "bump witness: mirrored-actor: the scene drew nothing.");
        return 1;
    }

    measured = bw_probe(st);
    BrLogInfo("RT", "bump witness: %-14s predicted shade %3d, measured %3d; with w carried unchanged the frame would have predicted %3d.",
              "mirrored-actor", (int)floor(predicted + 0.5), measured, (int)floor(unflipped + 0.5));

    if(fabs((double)measured - predicted) > BW_TOLERANCE) {
        BrLogError("RT", "bump witness: mirrored-actor: measured shade %d but the mirrored frame predicts %.2f (tolerance %d).", measured,
                   predicted, BW_TOLERANCE);
        return 1;
    }

    return 0;
}

/*
 * The barycentric weights of a point in a triangle's own projection onto the xy plane, and
 * whether the point is inside it. The camera looks down -Z with a parallel projection, so the
 * pixel a point falls in is its xy position, and the rasteriser's interpolation between the
 * corners is these weights.
 */
static br_boolean bw_barycentric(double px, double py, const bw_corner *a, const bw_corner *b, const bw_corner *c, double w[3])
{
    const double e0[2] = {b->p[0] - a->p[0], b->p[1] - a->p[1]};
    const double e1[2] = {c->p[0] - a->p[0], c->p[1] - a->p[1]};
    const double d[2]  = {px - a->p[0], py - a->p[1]};
    const double det   = e0[0] * e1[1] - e0[1] * e1[0];
    double       v, u;

    if(det == 0.0)
        return BR_FALSE;

    v = (e1[1] * d[0] - e1[0] * d[1]) / det;
    u = (e0[0] * d[1] - e0[1] * d[0]) / det;

    w[0] = 1.0 - u - v;
    w[1] = v;
    w[2] = u;

    return w[0] > 0.0 && w[1] > 0.0 && w[2] > 0.0 ? BR_TRUE : BR_FALSE;
}

/*
 * The twisted patch. The probe is the centre of the pixel BW_TWIST_DX right of the frame centre,
 * whose world position the parallel camera fixes: the pixel covers (BW_TWIST_DX) and
 * (BW_TWIST_DX + 1) of BW_VIEW across BW_SIZE, so its centre is at
 * (BW_TWIST_DX + 0.5) * BW_VIEW / BW_SIZE. The prediction interpolates the corners' normals and
 * tangents with the weights that pixel has in the triangle that covers it, projects the
 * interpolated tangent into the interpolated normal's plane, normalises it, and puts the texel
 * through the frame that results. The unprojected tangent is what the case would measure without
 * the projection, and it is reported beside the prediction: the two must differ by more than the
 * tolerance for the case to be measuring anything.
 */
static int bw_twist_case(bw_state *st)
{
    static const int tri[2][3] = {
        {0, 1, 2},
        {0, 2, 3}
    };
    bw_corner  corners[4];
    br_vector3 n_interp, t_interp, t_unit, t_projected;
    double     probe_x     = ((double)BW_TWIST_DX + 0.5) * (double)BW_VIEW / (double)BW_SIZE;
    double     predicted   = 0.0;
    double     unprojected = 0.0;
    double     skew;
    int        measured;
    br_boolean found = BR_FALSE;

    for(int i = 0; i < 4; ++i)
        bw_twist_corner(i, &corners[i]);

    for(int f = 0; f < 2 && !found; ++f) {
        double weight[3];
        double sum[3];

        if(!bw_barycentric(probe_x, 0.0, &corners[tri[f][0]], &corners[tri[f][1]], &corners[tri[f][2]], weight))
            continue;

        found = BR_TRUE;

        for(int k = 0; k < 3; ++k) {
            sum[k] = 0.0;
            for(int c = 0; c < 3; ++c)
                sum[k] += weight[c] * corners[tri[f][c]].n[k];
        }
        BrVector3SetFloat(&n_interp, (float)sum[0], (float)sum[1], (float)sum[2]);
        BrVector3Normalise(&n_interp, &n_interp);

        for(int k = 0; k < 3; ++k) {
            sum[k] = 0.0;
            for(int c = 0; c < 3; ++c)
                sum[k] += weight[c] * corners[tri[f][c]].t[k];
        }
        BrVector3SetFloat(&t_interp, (float)sum[0], (float)sum[1], (float)sum[2]);
        BrVector3Normalise(&t_unit, &t_interp);

        /* The tangent projected into the interpolated normal's plane, then normalised. */
        BrVector3Scale(&t_projected, &n_interp, BrVector3Dot(&n_interp, &t_interp));
        BrVector3Sub(&t_projected, &t_interp, &t_projected);
        BrVector3Normalise(&t_projected, &t_projected);

        {
            double     tn[3], bn[3], tp[3], bp[3], nn[3];
            double     w_sign = weight[0] * corners[tri[f][0]].w + weight[1] * corners[tri[f][1]].w + weight[2] * corners[tri[f][2]].w;
            br_vector3 cross_nt;

            for(int k = 0; k < 3; ++k) {
                nn[k] = BrScalarToFloat(n_interp.v[k]);
                tn[k] = BrScalarToFloat(t_unit.v[k]);
                tp[k] = BrScalarToFloat(t_projected.v[k]);
            }

            BrVector3Cross(&cross_nt, &n_interp, &t_unit);
            for(int k = 0; k < 3; ++k)
                bn[k] = BrScalarToFloat(cross_nt.v[k]) * (w_sign < 0.0 ? -1.0 : 1.0);

            BrVector3Cross(&cross_nt, &n_interp, &t_projected);
            for(int k = 0; k < 3; ++k)
                bp[k] = BrScalarToFloat(cross_nt.v[k]) * (w_sign < 0.0 ? -1.0 : 1.0);

            predicted   = bw_frame_shade(st, tp, bp, nn, bw_normal_twisted);
            unprojected = bw_frame_shade(st, tn, bn, nn, bw_normal_twisted);
        }
    }

    if(!found) {
        BrLogError("RT", "bump witness: twisted-patch: the probe at x %.3f is outside both triangles.", probe_x);
        return 1;
    }

    /* How far the interpolated tangent is out of the interpolated normal's plane. */
    skew = fabs(BrScalarToFloat(BrVector3Dot(&n_interp, &t_interp)) / BrScalarToFloat(BrVector3Length(&t_interp)));

    BrLogInfo("RT",
              "bump witness: twisted-patch: the interpolated tangent is %.2f degrees out of the tangent plane; the projected "
              "frame predicts %6.2f and the unprojected one %6.2f.",
              asin(skew > 1.0 ? 1.0 : skew) * 180.0 / 3.14159265358979323846, predicted, unprojected);

    if(skew < 0.1 || fabs(predicted - unprojected) <= (double)BW_TOLERANCE) {
        BrLogError("RT", "bump witness: twisted-patch: the interpolated frame is not skewed enough to tell the two frames apart.");
        return 1;
    }

    if(bw_render(st, st->model_twist, st->map_twisted) != BRE_OK) {
        BrLogError("RT", "bump witness: twisted-patch: could not render.");
        return 1;
    }

    measured = bw_probe_at(st, BW_SIZE / 2 + BW_TWIST_DX, BW_SIZE / 2);
    BrLogInfo("RT", "bump witness: %-14s predicted shade %3d, measured %3d; the unprojected frame would have predicted %3d.",
              "twisted-patch", (int)floor(predicted + 0.5), measured, (int)floor(unprojected + 0.5));

    if(fabs((double)measured - predicted) > BW_TOLERANCE) {
        BrLogError("RT", "bump witness: twisted-patch: measured shade %d but the projected frame predicts %.2f (tolerance %d).", measured,
                   predicted, BW_TOLERANCE);
        return 1;
    }

    return 0;
}

/*
 * The vertex's frame on a mapping with no area. The mapping names no +U, so the derivative frame
 * the shader falls back to cannot be built and the vertex's own frame is the only one that can
 * perturb the normal. The frame is the world axes: t = +X, w = +1 so b = +Y, n = +Z.
 */
static int bw_vertex_frame_case(bw_state *st)
{
    static const double t[3]        = {1.0, 0.0, 0.0};
    static const double b[3]        = {0.0, 1.0, 0.0};
    static const double n[3]        = {0.0, 0.0, 1.0};
    double              predicted   = bw_frame_shade(st, t, b, n, bw_normal_identity);
    double              unperturbed = bw_frame_shade(st, t, b, n, bw_normal_neutral);
    int                 measured;

    if(fabs(predicted - unperturbed) <= (double)BW_TOLERANCE) {
        BrLogError("RT",
                   "bump witness: vertex-frame: the frame predicts %.2f and an unperturbed normal %.2f, so the case cannot tell "
                   "them apart.",
                   predicted, unperturbed);
        return 1;
    }

    if(bw_render(st, st->model_degenerate, st->map_identity) != BRE_OK) {
        BrLogError("RT", "bump witness: vertex-frame: could not render.");
        return 1;
    }

    measured = bw_probe(st);
    BrLogInfo("RT", "bump witness: %-14s predicted shade %3d, measured %3d; with no vertex frame the quad would read %3d.", "vertex-frame",
              (int)floor(predicted + 0.5), measured, (int)floor(unperturbed + 0.5));

    if(fabs((double)measured - predicted) > BW_TOLERANCE) {
        BrLogError("RT", "bump witness: vertex-frame: measured shade %d but the vertex's frame predicts %.2f (tolerance %d).", measured,
                   predicted, BW_TOLERANCE);
        return 1;
    }

    return 0;
}

/*
 * The material's map chain
 *
 * br_vertex::t is the frame of the *model's* UV, and a bump map is not sampled there: the
 * shaders sample it at mapTransform(bumpMapTransform(surfaceUV)), whose linear part one of
 * the chains below writes down. The texel is a direction in the frame of that co-ordinate,
 * so the bump-space axes are the vertex frame's carried back through the inverse of the
 * chain:
 *
 *     [T_b, B_b] = [T_v, B_v] * inverse(L)
 *
 * The chain is written in br_matrix23's order - linear[i][j], i the axis that goes in and j
 * the component that comes out, uv_out[j] = sum over i of uv_in[i] * linear[i][j] - so the
 * inverse's j-th row carries the vertex's two axes onto the chain's j-th axis, and
 * T_b = inverse(0, 0) * T_v + inverse(0, 1) * B_v.
 * GLSL's mat2 holds the same matrix transposed, and that is what the shaders compose: their
 * mat2(map_transform) * mat2(bump_map_transform) is this product with the indices the other
 * way round. The two are one frame, and only a chain that is neither a translation nor a
 * positive uniform scale can tell them apart, so the controls below cannot catch the
 * transpose and the other three cases are what do.
 *
 *   chain-identity  the identity: the controls. A chain that is a translation or a positive
 *                   uniform scale cannot move the frame, so both must predict the identity
 *                   case's number to the last bit - comparing the doubles, not a band, since
 *                   a composition that is off by a rounding still passes a tolerance.
 *   chain-scale     a uniform 2x scale, which is the only chain any fixture has:
 *                   scene-bump-tiled's bump_map_transform.
 *   chain-rotate    the bump map's UVs turned a quarter turn, so the map's +U is world -Y. This
 *                   is the case the composition exists for: the bump map's own axes are not the
 *                   vertex's, and a shader that used the vertex frame as it stands would shade
 *                   the map as though the chain were the identity.
 *   chain-reflect   a mirror in U. The composed tangent flips, so the side cross(n, T) puts the
 *                   bitangent on flips with it, and w - which was the model's - is now the
 *                   wrong side: the frame's own w is recovered from the composed pair. A mirror
 *                   is its own transpose, so this case cannot catch a transposed chain.
 *   chain-shear     V gains two U-steps per V-step. The chain's two axes are not at right angles,
 *                   so the composed tangent turns; the frame is rebuilt from the tangent and the
 *                   normal, so it stays a unit frame and the texel keeps the angle it had off
 *                   the normal. Both are asserted: the tilt (printed) against the identity
 *                   case's, and the shade against the frame held as it was.
 */
typedef struct bw_chain {
    const char *name;
    double      linear[2][2]; /* br_matrix23 order: linear[i][j] is the i-th axis' j-th component */
    br_boolean  moves;        /* BR_FALSE where the chain must leave the frame exactly as it was */
} bw_chain;

static const bw_chain bw_chains[] = {
    {"chain-identity", {{1.0, 0.0}, {0.0, 1.0}},  BR_FALSE},
    {"chain-scale",    {{2.0, 0.0}, {0.0, 2.0}},  BR_FALSE},
    {"chain-rotate",   {{0.0, 1.0}, {-1.0, 0.0}}, BR_TRUE },
    {"chain-reflect",  {{-1.0, 0.0}, {0.0, 1.0}}, BR_TRUE },
    {"chain-shear",    {{1.0, 2.0}, {0.0, 1.0}},  BR_TRUE },
};

/* The chain as the material carries it. */
static void bw_chain_matrix(const bw_chain *c, br_matrix23 *m)
{
    BrMatrix23Identity(m);

    for(int i = 0; i < 2; ++i)
        for(int j = 0; j < 2; ++j)
            m->m[i][j] = BR_SCALAR(c->linear[i][j]);
}

/*
 * One chain, rendered on the witness's own identity quad: the model whose vertices carry the
 * frame the identity chart names, with the chain set on the material's bump_map_transform.
 * The prediction is that frame composed through the inverse of the chain, and the two frames it
 * must be told apart from are reported beside it - the vertex frame unchanged, which is what a
 * shader that ignored the chain would use, and, where the chain mirrors, the composed tangent
 * with the vertex's w carried, which is what a shader that ignored the composed handedness would
 * use.
 */
static int bw_chain_case(bw_state *st, const bw_chain *c)
{
    const bw_mapping *mapping = &bw_cases[0].mapping; /* the identity chart, which models[0] draws */
    br_matrix23       transform;
    br_vector3        n = BR_VECTOR3(0.0, 0.0, 1.0), world;
    br_vector3        dpdu, dpdv, t, b, term, cross_nt;
    br_scalar         w;
    double            det, inverse[2][2], vertex_w;
    double            tv[3], bv[3], nv[3], tb[3], bb[3], t_frame[3], b_frame[3], b_carried[3];
    double            predicted, carried, handedness, identity_predicted;
    double            tilt, identity_tilt, length, cx[3], side, vertex_side;
    int               failures = 0, measured;

    /* The frame the identity chart names, which bw_build_model() wrote onto the quad. */
    if(!bw_derivatives(mapping, &dpdu, &dpdv)) {
        BrLogError("RT", "bump witness: %s: the chart it composes onto names no frame.", c->name);
        return 1;
    }

    BrVector3Scale(&term, &n, BrVector3Dot(&dpdu, &n));
    BrVector3Sub(&t, &dpdu, &term);
    BrVector3Normalise(&t, &t);
    BrVector3Cross(&cross_nt, &n, &t);
    w = BrVector3Dot(&cross_nt, &dpdv) < BR_SCALAR(0.0) ? BR_SCALAR(-1.0) : BR_SCALAR(1.0);
    BrVector3Scale(&b, &cross_nt, w);

    for(int i = 0; i < 3; ++i) {
        tv[i] = BrScalarToFloat(t.v[i]);
        bv[i] = BrScalarToFloat(b.v[i]);
        nv[i] = BrScalarToFloat(n.v[i]);
    }
    vertex_w = BrScalarToFloat(w);

    det = c->linear[0][0] * c->linear[1][1] - c->linear[0][1] * c->linear[1][0];

    if(det == 0.0) {
        BrLogError("RT", "bump witness: %s: the chain has no inverse, so it names no frame.", c->name);
        return 1;
    }

    /* The 2x2 inverse, in the same br_matrix23 order: the j-th row takes the axes onto the j-th. */
    inverse[0][0] = c->linear[1][1] / det;
    inverse[0][1] = -c->linear[0][1] / det;
    inverse[1][0] = -c->linear[1][0] / det;
    inverse[1][1] = c->linear[0][0] / det;

    for(int i = 0; i < 3; ++i) {
        tb[i] = inverse[0][0] * tv[i] + inverse[0][1] * bv[i];
        bb[i] = inverse[1][0] * tv[i] + inverse[1][1] * bv[i];
    }

    /* The tangent is normalised and the bitangent is recovered from it, as the shader does. */
    length = sqrt(tb[0] * tb[0] + tb[1] * tb[1] + tb[2] * tb[2]);
    for(int i = 0; i < 3; ++i)
        t_frame[i] = tb[i] / length;

    /*
     * B is cross(n, T) on the side the composed pair puts it, and that side - not the vertex's
     * w - is the handedness a mirroring chain reverses.
     */
    cx[0]       = nv[1] * t_frame[2] - nv[2] * t_frame[1];
    cx[1]       = nv[2] * t_frame[0] - nv[0] * t_frame[2];
    cx[2]       = nv[0] * t_frame[1] - nv[1] * t_frame[0];
    side        = cx[0] * bb[0] + cx[1] * bb[1] + cx[2] * bb[2] < 0.0 ? -1.0 : 1.0;
    vertex_side = vertex_w < 0.0 ? -1.0 : 1.0;

    for(int i = 0; i < 3; ++i) {
        b_frame[i]   = cx[i] * side;
        b_carried[i] = cx[i] * vertex_side;
    }

    predicted  = bw_frame_shade(st, t_frame, b_frame, nv, bw_normal_identity);
    carried    = bw_frame_shade(st, tv, bv, nv, bw_normal_identity);
    handedness = bw_frame_shade(st, t_frame, b_carried, nv, bw_normal_identity);

    bw_frame_normal(t_frame, b_frame, nv, bw_normal_identity, &world);
    tilt = bw_tilt_degrees(&world, &n);

    /*
     * The identity case's own prediction is the control's reference: the same texel and the same
     * light through the frame the identity chart names.
     */
    {
        br_vector3 identity_world;

        if(!bw_predict(st, &bw_cases[0], &identity_world, &identity_predicted)) {
            BrLogError("RT", "bump witness: %s: the identity case it is a control for has no frame.", c->name);
            return 1;
        }

        identity_tilt = bw_tilt_degrees(&identity_world, &n);
    }

    if(c->moves) {
        if(fabs(predicted - carried) <= (double)BW_TOLERANCE) {
            BrLogError("RT",
                       "bump witness: %s: the composed frame predicts %.6f and the vertex frame held as it was %.6f, so the case cannot "
                       "see the chain.",
                       c->name, predicted, carried);
            failures++;
        }
    } else if(predicted != identity_predicted) {
        BrLogError("RT",
                   "bump witness: %s: the chain composes to %.17g where the identity case predicts %.17g, and a chain that is a "
                   "translation or a positive uniform scale cannot move the frame at all.",
                   c->name, predicted, identity_predicted);
        failures++;
    }

    /* A shear turns the tangent but leaves the frame a unit frame, so the texel keeps its angle. */
    if(c->moves && fabs(tilt - identity_tilt) > 1e-6) {
        BrLogError("RT",
                   "bump witness: %s: the texel tilts %.6f degrees off the normal where the identity case's tilts %.6f, and a chain "
                   "that leaves the frame a unit frame cannot change that.",
                   c->name, tilt, identity_tilt);
        failures++;
    }

    /* A mirror reverses cross(n, t), so the vertex's w is the wrong side and the composed w is not. */
    if(det < 0.0 && fabs(predicted - handedness) <= (double)BW_TOLERANCE) {
        BrLogError("RT",
                   "bump witness: %s: carrying the vertex's w across a mirroring chain predicts %.6f and the composed handedness "
                   "%.6f, so the case cannot see which side the bitangent is on.",
                   c->name, handedness, predicted);
        failures++;
    }

    bw_chain_matrix(c, &transform);
    st->material->bump_map_transform = transform;

    if(bw_render(st, st->models[0], st->map_identity) != BRE_OK) {
        BrLogError("RT", "bump witness: %s: could not render.", c->name);
        BrMatrix23Identity(&st->material->bump_map_transform);
        return failures + 1;
    }

    BrMatrix23Identity(&st->material->bump_map_transform);
    st->material->bump_map = st->map_identity;
    BrMaterialUpdate(st->material, BR_MATU_ALL);

    if(!bw_coverage(st)) {
        BrLogError("RT", "bump witness: %s: the scene drew nothing.", c->name);
        return failures + 1;
    }

    measured = bw_probe(st);
    BrLogInfo("RT",
              "bump witness: %-14s predicted shade %3d, measured %3d, texel tilt %5.2f degrees off the normal; the vertex frame held "
              "as it was would have predicted %3d.",
              c->name, (int)floor(predicted + 0.5), measured, tilt, (int)floor(carried + 0.5));

    if(det < 0.0)
        BrLogInfo("RT", "bump witness: %-14s with the vertex's w carried across the chain instead it would have predicted %3d.", c->name,
                  (int)floor(handedness + 0.5));

    if(fabs((double)measured - predicted) > BW_TOLERANCE) {
        BrLogError("RT", "bump witness: %s: measured shade %d but the composed frame predicts %.2f (tolerance %d).", c->name, measured,
                   predicted, BW_TOLERANCE);
        failures++;
    }

    return failures;
}

static int bw_chain_cases(bw_state *st)
{
    int failures = 0;

    for(br_size_t i = 0; i < BR_ASIZE(bw_chains); ++i)
        failures += bw_chain_case(st, &bw_chains[i]);

    return failures;
}

/*
 * Every case above is a flat quad whose four vertices carry one frame, so the interpolated
 * tangent of the fragment is that frame's tangent and the interpolated normal is its normal: they
 * are perpendicular by construction, the projection changes nothing, and the cases above measure
 * the frame and not the interpolation. This states it for each of them rather than leaving it to
 * be assumed, which is also what makes the twisted patch's failure meaningful.
 */
static int bw_flat_skew_check(const bw_state *st)
{
    int failures = 0;

    for(br_size_t i = 0; i < BR_ASIZE(bw_cases); ++i) {
        br_vector3 dpdu, dpdv, n = BR_VECTOR3(0.0, 0.0, 1.0), t, term;
        br_scalar  dot;

        if(!bw_derivatives(&bw_cases[i].mapping, &dpdu, &dpdv)) {
            BrLogInfo("RT", "bump witness: %-14s its mapping names no frame, so it has no interpolation to skew.", bw_cases[i].name);
            continue;
        }

        BrVector3Scale(&term, &n, BrVector3Dot(&dpdu, &n));
        BrVector3Sub(&t, &dpdu, &term);
        BrVector3Normalise(&t, &t);
        dot = BrVector3Dot(&t, &n);

        BrLogInfo("RT", "bump witness: %-14s its frame is perpendicular to its normal by %g, so projecting it moves nothing.",
                  bw_cases[i].name, BrScalarToFloat(dot) < 0 ? -BrScalarToFloat(dot) : BrScalarToFloat(dot));

        if(BR_ABS(dot) > BR_SCALAR(1e-6)) {
            BrLogError("RT",
                       "bump witness: %s: the flat quad's tangent is %g off its normal, so the interpolation already skews the "
                       "frame the cases above measure.",
                       bw_cases[i].name, BrScalarToFloat(dot));
            failures++;
        }
    }

    return failures;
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

    failures += bw_flat_skew_check(st);
    failures += bw_mirror_case(st);
    failures += bw_twist_case(st);
    failures += bw_vertex_frame_case(st);
    failures += bw_chain_cases(st);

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
    if(state.map_twisted != NULL)
        BrPixelmapFree(state.map_twisted);
    if(state.depth != NULL)
        BrPixelmapFree(state.depth);
    if(state.offscreen != NULL)
        BrPixelmapFree(state.offscreen);
    if(state.material != NULL)
        BrMaterialFree(state.material);
    for(br_size_t i = 0; i < BR_ASIZE(state.models); ++i)
        if(state.models[i] != NULL)
            BrModelFree(state.models[i]);
    if(state.model_twist != NULL)
        BrModelFree(state.model_twist);
    if(state.model_degenerate != NULL)
        BrModelFree(state.model_degenerate);
    if(state.world != NULL)
        BrActorFree(state.world);

    return r;
}
