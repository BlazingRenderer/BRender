/*
 * The tangent-weld witness.
 *
 * BrModelUpdate prepares a model into groups of welded vertices, and what decides that two
 * source vertices are one prepared vertex is the vertex's *identity*. When the caller supplies
 * tangents they are part of it, because a fragment reads its frame from the vertex it came from,
 * and a group that welded two different frames into one loses the other. None of that is
 * visible in a picture: a model welded too far and a model welded correctly differ in which
 * frame one vertex carries, and a frame that reaches the wrong triangle shades it plausibly.
 * A stored frame would not see it either. So these cases assert on the prepared model itself.
 *
 * The prepared model is `br_model::prepared`, a `struct v11model` whose `struct v11group`
 * arrays are the DDI's (`<formats.h>`, which the target already links for its other DDI use).
 * That is the only internal this witness reads, and it is what the drivers read: `tangent` is
 * one `br_vector4` per prepared vertex, xyz the tangent and w the bitangent's sign, with w == 0
 * meaning the vertex has no frame at all - the state the shaders replace with a frame derived
 * from the mapping. `vertex_user` names the source vertex each prepared vertex was welded from,
 * so a case can say which *source* vertex ended up with which frame.
 *
 * Five cases:
 *
 *   mirrored-chart    two consistently wound triangles that share an edge, with the third
 *                     vertices on the same side of it in UV space: the shared corners have
 *                     opposite UV orientation, so the two triangles name different tangent
 *                     spaces for one vertex. The vertex's corners disagree, and a vertex whose
 *                     corners disagree keeps w = 0 rather than one triangle's frame, which
 *                     would be wrong for the other. Every vertex whose corners agree must carry
 *                     exactly the frame of its own triangle.
 *   face-order        the same model with its two faces listed in the opposite order prepares
 *                     to the same vertex count and the same frame per source vertex.
 *   supplied-weld     source vertices identical in position, normal and mapping but differing in
 *                     their supplied frame stay distinct, and one with no frame does not merge
 *                     with one that has one.
 *   tangent-update    two twins with the same supplied frame weld; changing one and asking for
 *                     BR_MODU_VERTEX_TANGENTS leaves them distinct, each with its own frame.
 *   invalid-frames    a w of 0 welds whatever the xyz bytes are; a usable frame never welds with
 *                     an absent one; a NaN or an infinity in a frame is absent rather than an
 *                     ordering the sort cannot be repaired from; and the result does not depend
 *                     on the order the faces are listed in.
 *
 * Every model is built through the public API - BrModelAllocate, vertices, faces,
 * BrModelUpdate - and every expectation is computed from the geometry the case wrote down.
 * There is no fixture, no device and no pixel: the cases are properties of preparation.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include <brender.h>
#include <brddi.h>
#include <formats.h>

#include "rt_demo.h"
#include "tangentwitness.h"

/* A frame as the prepared group holds it: xyz the tangent, w the bitangent's sign. */
typedef br_vector4 tw_frame;

/*
 * How far a generated frame may sit from the one the face's own chart names. MikkTSpace works
 * in float and this witness in double, so the two agree to about a part in ten million; a frame
 * taken from the wrong chart is tens of degrees away.
 */
#define TW_MIKK_TOLERANCE 2e-5

static int tw_failures;

#define TW_FAIL(...)                   \
    do {                               \
        BrLogError("RT", __VA_ARGS__); \
        tw_failures++;                 \
    } while(0)

/* A source vertex, as a case writes it down. */
typedef struct tw_source_vertex {
    double p[3];
    double n[3];
    double uv[2];
    double t[3]; /* the supplied frame; no frame when w is 0 */
    double w;
} tw_source_vertex;

/* The one group a single-material witness model prepares to: the table a case asserts on. */
static const struct v11group *tw_group(const br_model *model, const char *what)
{
    const struct v11model *v11m = model->prepared;

    if(v11m == NULL) {
        TW_FAIL("%s: the model was not prepared at all.", what);
        return NULL;
    }

    if(v11m->ngroups != 1) {
        TW_FAIL("%s: the model prepared into %d groups, and this witness gives every face one material.", what, (int)v11m->ngroups);
        return NULL;
    }

    return &v11m->groups[0];
}

/* The prepared vertex the source vertex `src` was welded into, or -1 when it was merged away. */
static int tw_prepared_of_source(const struct v11group *g, int src)
{
    for(int v = 0; v < g->nvertices; ++v)
        if(g->vertex_user[v] == src)
            return v;

    return -1;
}

static void tw_frame_text(const tw_frame *f, char *out, size_t size)
{
    snprintf(out, size, "(%+.4f, %+.4f, %+.4f) w %+.0f", BrScalarToFloat(f->v[0]), BrScalarToFloat(f->v[1]), BrScalarToFloat(f->v[2]),
             BrScalarToFloat(f->v[3]));
}

/* Whether the frame is present at all: w is a sign, and 0 is no sign. */
static br_boolean tw_frame_absent(const tw_frame *f)
{
    return f->v[3] == BR_SCALAR(0.0) ? BR_TRUE : BR_FALSE;
}

/* Whether two frames are the same frame: the sign exactly, because it is a sign, and the
 * direction to `tolerance`. */
static br_boolean tw_frame_same(const tw_frame *a, const tw_frame *b, double tolerance)
{
    if(a->v[3] != b->v[3])
        return BR_FALSE;

    for(int i = 0; i < 3; ++i)
        if(fabs((double)BrScalarToFloat(a->v[i]) - (double)BrScalarToFloat(b->v[i])) > tolerance)
            return BR_FALSE;

    return BR_TRUE;
}

static br_model *tw_build_model(const char *name, br_material *material, const tw_source_vertex *vertices, int nvertices,
                                const int faces[][3], int nfaces, br_uint_32 flags)
{
    br_model *model = BrModelAllocate(name, nvertices, nfaces);

    if(model == NULL)
        return NULL;

    for(int i = 0; i < nvertices; ++i) {
        br_vertex *v = model->vertices + i;

        BrVector3SetFloat(&v->p, (float)vertices[i].p[0], (float)vertices[i].p[1], (float)vertices[i].p[2]);
        v->map.v[0] = BR_SCALAR(vertices[i].uv[0]);
        v->map.v[1] = BR_SCALAR(vertices[i].uv[1]);
        v->n.v[0]   = BrScalarToFraction(BR_SCALAR(vertices[i].n[0]));
        v->n.v[1]   = BrScalarToFraction(BR_SCALAR(vertices[i].n[1]));
        v->n.v[2]   = BrScalarToFraction(BR_SCALAR(vertices[i].n[2]));
        v->t.v[0]   = BR_FRACTION(vertices[i].t[0]);
        v->t.v[1]   = BR_FRACTION(vertices[i].t[1]);
        v->t.v[2]   = BR_FRACTION(vertices[i].t[2]);
        v->t.v[3]   = BR_FRACTION(vertices[i].w);
    }

    for(int f = 0; f < nfaces; ++f) {
        model->faces[f].vertices[0] = (br_uint_16)faces[f][0];
        model->faces[f].vertices[1] = (br_uint_16)faces[f][1];
        model->faces[f].vertices[2] = (br_uint_16)faces[f][2];
        model->faces[f].material    = material;
    }

    /*
     * UPDATEABLE keeps the source vertices after the prepare, which every case here reads back
     * through vertex_user, and it is what the incremental case changes and re-prepares.
     */
    model->flags |= BR_MODF_UPDATEABLE | flags;
    BrModelUpdate(model, BR_MODU_ALL);
    return model;
}

/*
 * The frame a face's own chart names, from its three corners, by MikkTSpace's own rule: the
 * tangent is the mapping's +U direction, normalised, and w is the sign of the face's UV area
 * (the `fS` factor of its equation 18, which is what its `fSign` reports). That is the frame
 * prepmesh's generator stores for a corner of a flat face, and it is derived from the model's
 * own positions and mapping rather than from what a case wrote into br_vertex::t, so a
 * generated frame is tested rather than echoed.
 */
static br_boolean tw_face_chart(const br_model *model, int f, tw_frame *out)
{
    const br_face    *face = model->faces + f;
    const br_vector3 *p[3];
    const br_vector2 *uv[3];
    double            a[2], b[2];
    double            m0[3], m1[3];
    double            det, dpdu[3], length;
    int               i;

    for(i = 0; i < 3; ++i) {
        p[i]  = &model->vertices[face->vertices[i]].p;
        uv[i] = &model->vertices[face->vertices[i]].map;
    }

    a[0] = (double)BrScalarToFloat(uv[1]->v[0]) - (double)BrScalarToFloat(uv[0]->v[0]);
    a[1] = (double)BrScalarToFloat(uv[1]->v[1]) - (double)BrScalarToFloat(uv[0]->v[1]);
    b[0] = (double)BrScalarToFloat(uv[2]->v[0]) - (double)BrScalarToFloat(uv[0]->v[0]);
    b[1] = (double)BrScalarToFloat(uv[2]->v[1]) - (double)BrScalarToFloat(uv[0]->v[1]);

    det = a[0] * b[1] - b[0] * a[1];
    if(det == 0.0)
        return BR_FALSE;

    for(i = 0; i < 3; ++i) {
        m0[i]   = (double)BrScalarToFloat(p[1]->v[i]) - (double)BrScalarToFloat(p[0]->v[i]);
        m1[i]   = (double)BrScalarToFloat(p[2]->v[i]) - (double)BrScalarToFloat(p[0]->v[i]);
        dpdu[i] = (b[1] * m0[i] - a[1] * m1[i]) / det;
    }

    length = sqrt(dpdu[0] * dpdu[0] + dpdu[1] * dpdu[1] + dpdu[2] * dpdu[2]);
    if(length == 0.0)
        return BR_FALSE;

    for(i = 0; i < 3; ++i)
        out->v[i] = BR_SCALAR(dpdu[i] / length);

    out->v[3] = BR_SCALAR(det > 0.0 ? 1.0 : -1.0);
    return BR_TRUE;
}

/*
 * What the corners naming one prepared vertex give it: BR_TRUE with `frame` and `ncorners` set
 * when every corner agrees, BR_FALSE when two of them named different frames. `ncorners` counts
 * the corners either way.
 */
static br_boolean tw_corners_agree(const br_model *model, const struct v11group *g, int v, tw_frame *frame, int *ncorners)
{
    br_boolean agree = BR_TRUE, have = BR_FALSE;
    tw_frame   first = {
        {BR_SCALAR(0.0), BR_SCALAR(0.0), BR_SCALAR(0.0), BR_SCALAR(0.0)}
    };
    int n = 0;

    for(int f = 0; f < g->nfaces; ++f)
        for(int i = 0; i < 3; ++i) {
            tw_frame corner;

            if(g->vertex_numbers[f].v[i] != v)
                continue;

            if(!tw_face_chart(model, (int)g->face_user[f], &corner)) {
                TW_FAIL("prepared vertex %d: face %d's mapping has no area, so it names no frame.", v, (int)g->face_user[f]);
                return BR_FALSE;
            }

            if(!have) {
                first = corner;
                have  = BR_TRUE;
            } else if(!tw_frame_same(&first, &corner, TW_MIKK_TOLERANCE)) {
                agree = BR_FALSE;
            }

            n++;
        }

    *ncorners = n;
    *frame    = first;
    return have ? agree : BR_FALSE;
}

/* How many of the model's faces name the source vertex `src`. */
static int tw_faces_naming(const br_model *model, int src)
{
    int n = 0;

    for(int f = 0; f < model->nfaces; ++f)
        for(int i = 0; i < 3; ++i)
            if(model->faces[f].vertices[i] == src)
                n++;

    return n;
}

/*
 * Two prepared models as structure: the group's counts, the frames of all its vertices as a set,
 * and the frame of every source vertex that is a representative in both. Which source vertex a
 * welded class names is the sort's choice among vertices that are identical in identity, so it is
 * not a property of the model; the class and the frame it carries are. Returns the number of
 * differences found.
 */
static int tw_structure_delta(const br_model *a, const br_model *b, const char *what)
{
    const struct v11group *ga, *gb;
    br_boolean            *matched;
    int                    failures = 0;

    if(a->prepared == NULL || b->prepared == NULL) {
        TW_FAIL("%s: a model was not prepared.", what);
        return 1;
    }

    ga = tw_group(a, what);
    gb = tw_group(b, what);
    if(ga == NULL || gb == NULL)
        return 1;

    if(ga->nvertices != gb->nvertices || ga->nfaces != gb->nfaces) {
        TW_FAIL("%s: the two face orders prepared to %d vertices and %d faces against %d and %d.", what, (int)ga->nvertices,
                (int)ga->nfaces, (int)gb->nvertices, (int)gb->nfaces);
        failures++;
    }

    matched = BrMemAllocate((br_size_t)(gb->nvertices > 0 ? gb->nvertices : 1) * sizeof(*matched), BR_MEMORY_SCRATCH);
    if(matched == NULL) {
        TW_FAIL("%s: no room to compare the two prepared sets.", what);
        return failures + 1;
    }

    for(int v = 0; v < gb->nvertices; ++v)
        matched[v] = BR_FALSE;

    for(int v = 0; v < ga->nvertices; ++v) {
        int found = -1;

        for(int w = 0; w < gb->nvertices && found < 0; ++w)
            if(!matched[w] && tw_frame_absent(&ga->tangent[v]) == tw_frame_absent(&gb->tangent[w]) &&
               tw_frame_same(&ga->tangent[v], &gb->tangent[w], TW_MIKK_TOLERANCE))
                found = w;

        if(found < 0) {
            char text[96];

            tw_frame_text(&ga->tangent[v], text, sizeof(text));
            TW_FAIL("%s: one face order prepared a vertex carrying %s and the other has none like it.", what, text);
            failures++;
            continue;
        }

        matched[found] = BR_TRUE;
    }

    /* And the source vertices that are representatives in both carry the frame they carry. */
    for(int v = 0; v < ga->nvertices; ++v) {
        const int src = (int)ga->vertex_user[v];
        const int w   = tw_prepared_of_source(gb, src);

        if(w < 0)
            continue;

        if(!tw_frame_same(&ga->tangent[v], &gb->tangent[w], TW_MIKK_TOLERANCE)) {
            char text_a[96], text_b[96];

            tw_frame_text(&ga->tangent[v], text_a, sizeof(text_a));
            tw_frame_text(&gb->tangent[w], text_b, sizeof(text_b));
            TW_FAIL("%s: source vertex %d carries %s in one face order and %s in the other.", what, src, text_a, text_b);
            failures++;
        }
    }

    BrMemFree(matched);
    return failures;
}

/*
 * The mirrored chart: two consistently wound triangles sharing the edge p0-p1, with both third
 * vertices above that edge in UV space. The shared corners therefore have opposite UV
 * orientation, which is ordinary authoring for a mirrored chart, and the two triangles name
 * different tangent spaces for one vertex.
 */
static void tw_case_mirrored_chart(br_material *material)
{
    static const tw_source_vertex v[4] = {
        {{-2.0, -2.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, 0.0}, {0.0, 0.0, 0.0}, 0.0},
        {{2.0, -2.0, 0.0},  {0.0, 0.0, 1.0}, {1.0, 0.0}, {0.0, 0.0, 0.0}, 0.0},
        {{0.0, 2.0, 0.0},   {0.0, 0.0, 1.0}, {0.5, 1.0}, {0.0, 0.0, 0.0}, 0.0},
        {{0.0, -4.0, 0.0},  {0.0, 0.0, 1.0}, {0.5, 1.0}, {0.0, 0.0, 0.0}, 0.0},
    };
    static const int faces[2][3] = {
        {0, 1, 2},
        {1, 0, 3}
    };
    static const int reversed[2][3] = {
        {1, 0, 3},
        {0, 1, 2}
    };
    br_model              *model = tw_build_model("tw-mirrored-chart", material, v, 4, faces, 2, 0);
    br_model              *other;
    const struct v11group *g;
    const int              before    = tw_failures;
    int                    conflicts = 0, shared = 0, sides[2] = {0, 0};

    if(model == NULL) {
        TW_FAIL("mirrored-chart: could not build the model.");
        return;
    }

    if((g = tw_group(model, "mirrored-chart")) == NULL) {
        BrModelFree(model);
        return;
    }

    if(g->nvertices != 4 || g->nfaces != 2)
        TW_FAIL("mirrored-chart: prepared to %d vertices and %d faces, expected the four vertices and two faces it was built from.",
                (int)g->nvertices, (int)g->nfaces);

    for(int pv = 0; pv < g->nvertices; ++pv) {
        const int src = (int)g->vertex_user[pv];
        tw_frame  agreed;
        int       ncorners = 0;
        char      text[96];

        if(!tw_corners_agree(model, g, pv, &agreed, &ncorners)) {
            conflicts++;

            if(tw_frame_absent(&agreed))
                TW_FAIL("mirrored-chart: prepared vertex %d has corners with no frame of their own.", pv);

            tw_frame_text(&agreed, text, sizeof(text));

            if(!tw_frame_absent(&g->tangent[pv])) {
                TW_FAIL("mirrored-chart: source vertex %d is named by corners with different frames but carries w %+g instead of no frame.",
                        src, BrScalarToFloat(g->tangent[pv].v[3]));
            } else {
                BrLogInfo("RT",
                          "tangent witness: mirrored-chart: source vertex %d is named by %d corners that disagree (%s and its mirror); it "
                          "carries no frame.",
                          src, ncorners, text);
            }
            continue;
        }

        if(!tw_frame_same(&g->tangent[pv], &agreed, TW_MIKK_TOLERANCE)) {
            char want[96];

            tw_frame_text(&agreed, text, sizeof(text));
            tw_frame_text(&g->tangent[pv], want, sizeof(want));
            TW_FAIL("mirrored-chart: source vertex %d carries %s, but its corners all name %s.", src, want, text);
            continue;
        }

        sides[agreed.v[3] < BR_SCALAR(0.0) ? 1 : 0]++;
        tw_frame_text(&agreed, text, sizeof(text));
        BrLogInfo("RT", "tangent witness: mirrored-chart: source vertex %d is named by %d corners that agree on %s.", src, ncorners, text);
    }

    for(int src = 0; src < model->nvertices; ++src)
        if(tw_faces_naming(model, src) > 1)
            shared++;

    if(conflicts != shared)
        TW_FAIL("mirrored-chart: %d prepared vertices had disagreeing corners, but %d source vertices are named by more than one face.",
                conflicts, shared);

    if(shared == 0)
        TW_FAIL("mirrored-chart: no vertex is shared, so the chart does not test a shared vertex at all.");

    if(sides[0] == 0 || sides[1] == 0)
        TW_FAIL("mirrored-chart: the chart prepared %d vertices with w = +1 and %d with w = -1; it has to produce both.", sides[0], sides[1]);

    /* The same model with its faces listed the other way round. */
    if((other = tw_build_model("tw-mirrored-chart-reversed", material, v, 4, reversed, 2, 0)) == NULL) {
        TW_FAIL("mirrored-chart: could not build the reversed model.");
        BrModelFree(model);
        return;
    }

    {
        const int delta_before = tw_failures;

        tw_failures += tw_structure_delta(model, other, "mirrored-chart");

        if(tw_failures == before && tw_failures == delta_before)
            BrLogInfo("RT",
                      "tangent witness: mirrored-chart: %d of %d prepared vertices carry no frame, and either face order prepares the same "
                      "frames.",
                      conflicts, (int)g->nvertices);
    }

    BrModelFree(other);
    BrModelFree(model);
}

/*
 * Supplied-tangent welding: three source vertices identical in position, normal and mapping, one
 * carrying frame A, one frame B and one no frame at all, and two more that carry A on their own
 * positions. Nothing about the welded three is the same surface to a shader, so all three have to
 * survive as prepared vertices of their own.
 */
static void tw_case_supplied_weld(br_material *material)
{
    static const tw_source_vertex v[5] = {
        {{0.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, 0.0}, {1.0, 0.0, 0.0}, 1.0},
        {{0.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, 0.0}, {0.0, 1.0, 0.0}, 1.0},
        {{0.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, 0.0}, {0.0, 0.0, 0.0}, 0.0},
        {{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {1.0, 0.0}, {1.0, 0.0, 0.0}, 1.0},
        {{0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, 1.0}, {1.0, 0.0, 0.0}, 1.0},
    };
    static const int faces[3][3] = {
        {0, 3, 4},
        {1, 3, 4},
        {2, 3, 4}
    };
    br_model *model = tw_build_model("tw-supplied-weld", material, v, 5, faces, 3, BR_MODF_CUSTOM_NORMALS | BR_MODF_CUSTOM_TANGENTS);
    const struct v11group *g;
    const int              before = tw_failures;

    if(model == NULL) {
        TW_FAIL("supplied-weld: could not build the model.");
        return;
    }

    if((g = tw_group(model, "supplied-weld")) == NULL) {
        BrModelFree(model);
        return;
    }

    if(g->nvertices != 5)
        TW_FAIL("supplied-weld: prepared to %d vertices, expected 5: one per source vertex, because no two of them are one surface.",
                (int)g->nvertices);

    for(int src = 0; src < 5; ++src) {
        const int pv = tw_prepared_of_source(g, src);
        tw_frame  want;
        char      text[96];

        if(pv < 0) {
            TW_FAIL("supplied-weld: source vertex %d was merged into another vertex's frame.", src);
            continue;
        }

        for(int i = 0; i < 3; ++i)
            want.v[i] = BR_SCALAR(v[src].t[i]);
        want.v[3] = BR_SCALAR(v[src].w);

        tw_frame_text(&want, text, sizeof(text));

        if(tw_frame_absent(&want) ? !tw_frame_absent(&g->tangent[pv]) : !tw_frame_same(&g->tangent[pv], &want, TW_MIKK_TOLERANCE)) {
            char got[96];

            tw_frame_text(&g->tangent[pv], got, sizeof(got));
            TW_FAIL("supplied-weld: source vertex %d was built to carry %s and prepared to %s.", src, text, got);
        }
    }

    if(tw_failures == before)
        BrLogInfo("RT",
                  "tangent witness: supplied-weld: %d source vertices prepared to %d vertices; the frame each one supplied is the frame it "
                  "carries.",
                  (int)model->nvertices, (int)g->nvertices);

    BrModelFree(model);
}

/*
 * An incremental update that moves a weld. Two source vertices are identical, frame included, so
 * a full prepare welds them into one. Changing one of the two frames and asking for
 * BR_MODU_VERTEX_TANGENTS has to undo that weld: the two are then different surfaces, and the
 * incremental path copies the frame of whichever one the prepared vertex names.
 */
static void tw_case_tangent_update(br_material *material)
{
    static const tw_source_vertex v[4] = {
        {{0.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, 0.0}, {1.0, 0.0, 0.0}, 1.0},
        {{0.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, 0.0}, {1.0, 0.0, 0.0}, 1.0},
        {{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {1.0, 0.0}, {1.0, 0.0, 0.0}, 1.0},
        {{0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, 1.0}, {1.0, 0.0, 0.0}, 1.0},
    };
    static const int faces[2][3] = {
        {0, 2, 3},
        {1, 2, 3}
    };
    br_model *model = tw_build_model("tw-tangent-update", material, v, 4, faces, 2, BR_MODF_CUSTOM_NORMALS | BR_MODF_CUSTOM_TANGENTS);
    const struct v11group *g;
    tw_frame               b, got;
    int                    a_vertex, b_vertex;
    char                   text[96];

    if(model == NULL) {
        TW_FAIL("tangent-update: could not build the model.");
        return;
    }

    if((g = tw_group(model, "tangent-update")) == NULL) {
        BrModelFree(model);
        return;
    }

    if(g->nvertices != 3)
        TW_FAIL("tangent-update: the twins carry the same frame, so they must weld into one vertex of 3; the model prepared %d.", (int)g->nvertices);
    else if(tw_prepared_of_source(g, 0) < 0 && tw_prepared_of_source(g, 1) < 0)
        TW_FAIL("tangent-update: neither twin reached a prepared vertex.");
    else if(tw_prepared_of_source(g, 0) >= 0 && tw_prepared_of_source(g, 1) >= 0)
        TW_FAIL("tangent-update: the twins carry the same frame and did not weld.");
    else
        BrLogInfo("RT", "tangent witness: tangent-update: the twins share a frame and prepared to one vertex out of 4 source vertices.");

    /* Move one twin's frame to +Y and ask for the tangents to be prepared again. */
    model->vertices[1].t.v[0] = BR_FRACTION(0.0);
    model->vertices[1].t.v[1] = BR_FRACTION(1.0);
    model->vertices[1].t.v[2] = BR_FRACTION(0.0);
    model->vertices[1].t.v[3] = BR_FRACTION(1.0);
    BrModelUpdate(model, BR_MODU_VERTEX_TANGENTS);

    if((g = tw_group(model, "tangent-update")) == NULL) {
        BrModelFree(model);
        return;
    }

    a_vertex = tw_prepared_of_source(g, 0);
    b_vertex = tw_prepared_of_source(g, 1);

    for(int i = 0; i < 3; ++i)
        b.v[i] = BR_SCALAR(i == 1 ? 1.0 : 0.0);
    b.v[3] = BR_SCALAR(1.0);

    if(g->nvertices != 4)
        TW_FAIL("tangent-update: after the update the model prepared to %d vertices; the two frames are different surfaces and must be 4.",
                (int)g->nvertices);

    if(a_vertex < 0 || b_vertex < 0) {
        TW_FAIL("tangent-update: after the update one of the twins has no prepared vertex of its own.");
    } else if(a_vertex == b_vertex) {
        TW_FAIL("tangent-update: after the update the twins are still one prepared vertex, which cannot carry both frames.");
    } else {
        if(g->tangent[a_vertex].v[0] != BR_SCALAR(1.0) || g->tangent[a_vertex].v[3] != BR_SCALAR(1.0)) {
            tw_frame_text(&g->tangent[a_vertex], text, sizeof(text));
            TW_FAIL("tangent-update: the unchanged twin's frame moved: %s.", text);
        }

        if(!tw_frame_same(&g->tangent[b_vertex], &b, TW_MIKK_TOLERANCE)) {
            tw_frame_text(&g->tangent[b_vertex], text, sizeof(text));
            TW_FAIL("tangent-update: the changed twin carries %s, not the +Y frame it was given.", text);
        }

        {
            char other_text[96];

            tw_frame_text(&g->tangent[a_vertex], text, sizeof(text));
            tw_frame_text(&g->tangent[b_vertex], other_text, sizeof(other_text));
            BrLogInfo("RT", "tangent witness: tangent-update: after BR_MODU_VERTEX_TANGENTS the twins carry %s and %s.", text, other_text);
        }
    }

    BrModelFree(model);
}

/*
 * Invalid and absent frames. A frame is a sign over a finite, non-zero direction; everything
 * else - w of 0, a NaN component, an infinity - is *absent*, and an absent frame is the one
 * value: two vertices carrying different numbers that are both absent are still one vertex, and
 * neither ever welds with a usable frame.
 *
 * Six source vertices share position, normal and mapping. Two disagree in their xyz with w = 0,
 * one carries a NaN, one an infinity, and there are two usable frames of opposite handedness.
 * The first four are one prepared vertex with no frame; the last two are one each.
 */
static void tw_case_invalid_frames(br_material *material)
{
    static const tw_source_vertex v[8] = {
        {{0.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, 0.0}, {0.5, 0.25, 0.125},   0.0 },
        {{0.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, 0.0}, {0.75, -0.5, 0.25},   0.0 },
        {{0.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, 0.0}, {0.6, 0.8, 0.0},      1.0 },
        {{0.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, 0.0}, {NAN, 0.8, 0.0},      1.0 },
        {{0.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, 0.0}, {0.0, INFINITY, 0.0}, -1.0},
        {{0.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, 0.0}, {0.0, -1.0, 0.0},     -1.0},
        {{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {1.0, 0.0}, {0.6, 0.8, 0.0},      1.0 },
        {{0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, 1.0}, {0.6, 0.8, 0.0},      1.0 },
    };
    static const int faces[6][3] = {
        {0, 6, 7},
        {1, 6, 7},
        {2, 6, 7},
        {3, 6, 7},
        {4, 6, 7},
        {5, 6, 7}
    };
    static const int reversed[6][3] = {
        {5, 6, 7},
        {4, 6, 7},
        {3, 6, 7},
        {2, 6, 7},
        {1, 6, 7},
        {0, 6, 7}
    };
    br_model *model = tw_build_model("tw-invalid-frames", material, v, 8, faces, 6, BR_MODF_CUSTOM_NORMALS | BR_MODF_CUSTOM_TANGENTS);
    br_model *other;
    const struct v11group *g;
    const int              before = tw_failures;
    int                    absent_vertex, absent_src;
    char                   text[96];

    if(model == NULL) {
        TW_FAIL("invalid-frames: could not build the model.");
        return;
    }

    if((g = tw_group(model, "invalid-frames")) == NULL) {
        BrModelFree(model);
        return;
    }

    if(g->nvertices != 5)
        TW_FAIL("invalid-frames: prepared to %d vertices, expected 5: one for the four absent frames and one for each usable frame.",
                (int)g->nvertices);

    /*
     * A welded class names one of its members, so the four absent frames name one prepared
     * vertex between them. Which of the four names it is the sort's choice; that all four are in
     * it, and that it carries no frame, is the case.
     */
    absent_vertex = -1;
    absent_src    = -1;
    for(int src = 0; src < 6; ++src)
        if(src != 2 && src != 5 && tw_prepared_of_source(g, src) >= 0) {
            if(absent_vertex >= 0 && absent_vertex != tw_prepared_of_source(g, src))
                TW_FAIL("invalid-frames: the absent frames on source vertices %d and %d prepared to different vertices.", absent_src, src);
            absent_vertex = tw_prepared_of_source(g, src);
            absent_src    = src;
        }

    for(int src = 0; src < 6; ++src) {
        const int pv = tw_prepared_of_source(g, src);

        /* 2 and 5 carry usable frames; 0, 1, 3 and 4 carry no usable frame. */
        if(src == 2 || src == 5) {
            if(pv < 0)
                TW_FAIL("invalid-frames: source vertex %d carries a usable frame and was merged away.", src);
            else if(pv == absent_vertex)
                TW_FAIL("invalid-frames: the usable frame on source vertex %d welded with the absent ones.", src);
        } else if(pv >= 0 && pv != absent_vertex) {
            TW_FAIL("invalid-frames: source vertex %d carries no usable frame but did not weld with the other absent ones.", src);
        }
    }

    if(absent_vertex < 0)
        TW_FAIL("invalid-frames: no source vertex with an absent frame reached a prepared vertex.");
    else if(!tw_frame_absent(&g->tangent[absent_vertex])) {
        tw_frame_text(&g->tangent[absent_vertex], text, sizeof(text));
        TW_FAIL("invalid-frames: the vertex the absent frames welded into prepared to %s instead of no frame.", text);
    }

    if(tw_prepared_of_source(g, 5) == tw_prepared_of_source(g, 2) && tw_prepared_of_source(g, 2) >= 0)
        TW_FAIL("invalid-frames: the two usable frames welded into one vertex, and they are different surfaces.");

    if((other = tw_build_model("tw-invalid-frames-reversed", material, v, 8, reversed, 6, BR_MODF_CUSTOM_NORMALS | BR_MODF_CUSTOM_TANGENTS)) == NULL) {
        TW_FAIL("invalid-frames: could not build the reversed model.");
        BrModelFree(model);
        return;
    }

    tw_failures += tw_structure_delta(model, other, "invalid-frames");

    if(tw_failures == before)
        BrLogInfo(
            "RT",
            "tangent witness: invalid-frames: %d source vertices prepared to %d; the four with no usable frame are one vertex and each "
            "usable frame is its own, in either face order.",
            (int)model->nvertices, (int)g->nvertices);

    BrModelFree(other);
    BrModelFree(model);
}

static br_material *tw_new_material(const char *name)
{
    br_material *material = BrMaterialAllocate(name);

    if(material == NULL)
        return NULL;

    material->colour  = BR_COLOUR_RGB(255, 255, 255);
    material->opacity = 255;
    material->ka      = BR_SCALAR(0.0);
    material->kd      = BR_SCALAR(1.0);
    material->ks      = BR_SCALAR(0.0);
    return material;
}

br_error rt_tangent_witness_run(rt_demo *demo)
{
    br_material *material;

    (void)demo;
    tw_failures = 0;

    if((material = tw_new_material("rendertest-tangent-witness")) == NULL) {
        BrLogError("RT", "tangent witness: could not allocate the material.");
        return BRE_FAIL;
    }

    tw_case_mirrored_chart(material);
    tw_case_supplied_weld(material);
    tw_case_tangent_update(material);
    tw_case_invalid_frames(material);

    BrMaterialFree(material);

    if(tw_failures == 0)
        BrLogInfo("RT", "tangent witness passed (welding, frames and update against the geometry each case wrote down).");

    return tw_failures == 0 ? BRE_OK : BRE_FAIL;
}
