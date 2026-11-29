/*
 * Copyright (c) 1993-1995 Argonaut Technologies Limited. All rights reserved.
 *
 * $Id: prepmesh.c 1.10 1998/10/22 18:41:15 johng Exp $
 * $Locker: $
 *
 * Precompute information for triangle meshes:
 *	Face normals
 *	Vertex normals
 *	Edge numbers
 *	Bounding radius
 */

#include "v1db.h"
#include "vecifns.h"
#include "brassert.h"
#include "brmath.h"

#include "formats.h"
#include "mikktspace.h"

#define MODU_FACE_COPY_FLAGS (BR_MODU_FACE_COLOURS | BR_MODU_FACE_EQUATIONS)

#define MODU_VERTEX_COPY_FLAGS \
    (BR_MODU_VERTEX_POSITIONS | BR_MODU_VERTEX_COLOURS | BR_MODU_VERTEX_MAPPING | BR_MODU_VERTEX_NORMALS | BR_MODU_VERTEX_TANGENTS)

/*
 * The one flag that rebuilds a group's tangents on an incremental update.
 *
 * Generation is expensive - it welds, groups and sorts the whole group - and an
 * update that moves positions, mapping or normals can arrive once per frame on
 * a streamed mesh, where a per-chunk regeneration is a frame-time freeze rather
 * than a cost. So the caller opts in. A full prepare still generates; an
 * incremental update leaves the tangents pointing where the surface did until
 * the caller says the surface has changed enough to matter.
 */
#define MODU_VERTEX_TANGENT_FLAGS (BR_MODU_VERTEX_TANGENTS)

/*
 * Temporary structure used whilst processing normals and groups
 */
struct prep_vertex {
    br_vector3 n;
    br_uint_16 v;
    br_uint_16 f;
};

/*
 * Alignment for block in prepared area
 */
#define PREP_BOUNDARY 32
#define PREP_ALIGN(x) (((x) + (PREP_BOUNDARY - 1)) & ~(PREP_BOUNDARY - 1))

/*
 * Scratch space for edges - the temporary edge structures are hashed
 * on their first vertex - all similar vertices are the singly linked in
 * a chain
 */
struct pm_temp_edge {
    struct pm_temp_edge *next;  /* next in chain */
    br_uint_16           first; /* First vertex */
    br_uint_16           last;  /* Last Vertex */
    char                 other; /* Edge is used in other direction */
};

static struct pm_temp_edge  *pm_edge_table;
static struct pm_temp_edge **pm_edge_hash;

static char *pm_edge_scratch;
static int   num_edges = 0;

static int addEdge(br_uint_16 first, br_uint_16 last)
{
    struct pm_temp_edge *tep;

    /*
     * See if edge exists and can be used in other direction
     */
    for(tep = pm_edge_hash[last]; tep; tep = tep->next) {

        if(tep->last == first && tep->other == 0) {
            /*
             * Yup, flag as used and return index
             */
            tep->other = 1;
            return tep - pm_edge_table;
        }
    }

    /*
     * Create new edge
     */
    tep = pm_edge_table + num_edges;

    tep->first          = first;
    tep->last           = last;
    tep->other          = 0;
    tep->next           = pm_edge_hash[first];
    pm_edge_hash[first] = tep;

    return num_edges++;
}

/*
 * Build edge references for a group
 */
static void prepareEdges(struct v11group *group, br_model *model)
{
    br_size_t scratch_size;
    br_face  *mfp;
    //	struct v11face *fp;
    br_vector3_u16 *vertex_numbers;
    br_vector3_u16 *edges;
    //	br_vector4 * plane_equation;

    int f;

    scratch_size = group->nfaces * 3 * sizeof(*pm_edge_table) + group->nvertices * sizeof(*pm_edge_hash);

    pm_edge_scratch = BrScratchAllocate(scratch_size);

    /*
     * Divvy up scratch area and clear hash pointers
     */
    pm_edge_hash  = (struct pm_temp_edge **)pm_edge_scratch;
    pm_edge_table = (struct pm_temp_edge *)(pm_edge_scratch + group->nvertices * sizeof(*pm_edge_hash));

    BrMemSet(pm_edge_hash, 0, group->nvertices * sizeof(*pm_edge_hash));

    /*
     * Accumulate shared edges from each face
     */
    num_edges = 0;
    //	fp = group->faces;
    vertex_numbers = group->vertex_numbers;
    edges          = group->edges;

    for(f = 0; f < group->nfaces; f++, vertex_numbers++, edges++) {
        /*
         * Get a pointer back to original model face
         */
        mfp = model->faces + group->face_user[f];

        if(!(mfp->flags & BR_FACEF_COPLANAR_0))
            edges->v[0] = addEdge(vertex_numbers->v[0], vertex_numbers->v[1]) + 1;
        else
            edges->v[0] = 0;

        if(!(mfp->flags & BR_FACEF_COPLANAR_1))
            edges->v[1] = addEdge(vertex_numbers->v[1], vertex_numbers->v[2]) + 1;
        else
            edges->v[1] = 0;

        if(!(mfp->flags & BR_FACEF_COPLANAR_2))
            edges->v[2] = addEdge(vertex_numbers->v[2], vertex_numbers->v[0]) + 1;
        else
            edges->v[2] = 0;
    }

    group->nedges = num_edges + 1;

    BrScratchFree(pm_edge_scratch);
}

/*
 * Build per-face edge indices for each group in a model
 */
void BrPrepareEdges(br_model *model)
{
    int              g;
    struct v11model *v11m;

    /*
     * Do nothing if model has not been prepared
     */
    if(model->prepared)
        v11m = model->prepared;
    else
        return;

    for(g = 0; g < v11m->ngroups; g++)
        prepareEdges(v11m->groups + g, model);
}

/*
 * Context for the qsort comparison functions: qsort has no user parameter, so
 * the callers set these immediately before the sort.
 */
static br_model   *compareModel;
static br_uint_32 *face_group_key;

/*
 * Comparison function for qsorting pointers to faces by material address.
 */
static int BR_CALLBACK FacesCompareMaterial(const void *p1, const void *p2)
{
    const br_face *f1 = *(br_face **)p1, *f2 = *(br_face **)p2;

    if(f1->material > f2->material)
        return 1;
    if(f1->material < f2->material)
        return -1;

    return 0;
}

/*
 * Comparison function for qsorting pointers to faces into material groups.
 *
 * A face's group is keyed by the first face that uses its material, not by
 * the material's address: comparing the address made a group's position - and
 * so the draw order - a function of the heap, so a frame depended on what had
 * been loaded and rendered before it. Two primitives of different materials
 * at the same depth are resolved by draw order, so that moved the pixels at
 * every depth tie. First use is fixed by the model.
 *
 * Faces within a group are ordered by the model's own face index, which is
 * likewise fixed.
 */
static int BR_CALLBACK FacesCompare(const void *p1, const void *p2)
{
    const br_face *f1 = *(br_face **)p1, *f2 = *(br_face **)p2;
    br_ptrdiff_t   i1 = f1 - compareModel->faces, i2 = f2 - compareModel->faces;
    br_uint_32     k1 = face_group_key[i1], k2 = face_group_key[i2];

    if(k1 < k2)
        return -1;
    if(k1 > k2)
        return 1;

    return i1 < i2 ? -1 : (i1 > i2 ? 1 : 0);
}

/*
 * Compare temp vertices by  X,Y,Z
 */

static int BR_CALLBACK TVCompare_XYZ(const void *p1, const void *p2)
{
    const struct prep_vertex *tv1 = *(struct prep_vertex **)p1;
    const struct prep_vertex *tv2 = *(struct prep_vertex **)p2;
    struct br_vertex         *v1, *v2;
    int                       i;

    ASSERT(compareModel != NULL);

    if(tv1->v == tv2->v)
        return 0;

    v1 = compareModel->vertices + tv1->v;
    v2 = compareModel->vertices + tv2->v;

    for(i = 0; i < 3; i++) {
        if(v1->p.v[i] > v2->p.v[i])
            return 1;
        if(v1->p.v[i] < v2->p.v[i])
            return -1;
    }

    return 0;
}

/*
 * A NaN fails both comparisons, which is all a prepared model needs to refuse: a tangent that is
 * not a number must never reach a driver. This guards the supplied path and the guard MikkTSpace's
 * results pass through.
 */
static br_boolean TangentFinite(br_scalar s)
{
    return s >= BR_SCALAR_MIN && s <= BR_SCALAR_MAX;
}

/*
 * Whether a supplied br_vertex frame is a frame at all: a w that is exactly a handedness sign, and
 * a direction that is finite and not zero-length. Everything else - no tangent, a w that is no
 * sign, a direction that is a NaN, an infinity or a point - is *absent*, and the comparator below
 * treats every absent frame as the one value.
 */
static br_boolean TangentFrameUsable(const br_fvector4 *t)
{
    int i;

    if(t->v[3] != BR_FRACTION(1.0) && t->v[3] != BR_FRACTION(-1.0))
        return BR_FALSE;

    for(i = 0; i < 3; i++)
        if(!TangentFinite(t->v[i]))
            return BR_FALSE;

    return t->v[0] != BR_FRACTION(0.0) || t->v[1] != BR_FRACTION(0.0) || t->v[2] != BR_FRACTION(0.0);
}

/*
 * Compare temp vertices by supplied tangent: absent, then W, then X,Y,Z
 *
 * A tangent the caller supplied is part of a vertex's identity as much as its normal is. Two source
 * vertices that differ only in their frame are two surfaces to a shader, and the group that welds
 * them takes one frame for both (PrepareSuppliedGroupTangents), so the other authored frame would be
 * lost. A vertex carrying a frame therefore does not weld with one carrying another frame, nor with
 * one carrying none.
 *
 * BrQsort decides the welding with this comparison, so the comparison has to be a total order on
 * the states a supplied frame can be in, and the fields as they are do not make one: every
 * comparison against a NaN is false, so a vertex with a NaN component compared equal to several
 * distinct values at once, and welding on whatever order the sort then made of that cannot be
 * repaired by checking what the sort produced. So both sides are canonicalised first
 * (TangentFrameUsable): an unusable frame is absent, and every absent frame compares equal whatever
 * its bytes hold - two vertices with no frame are one vertex for identity purposes; a usable frame
 * compares its W and then its three finite components; and absent orders before usable, one
 * direction rather than whichever side the sort asks about.
 */

static int BR_CALLBACK TVCompare_Tangent(const void *p1, const void *p2)
{
    const struct prep_vertex *tv1 = *(struct prep_vertex **)p1;
    const struct prep_vertex *tv2 = *(struct prep_vertex **)p2;
    const br_fvector4        *t1, *t2;
    br_boolean                absent1, absent2;
    int                       i;

    ASSERT(compareModel != NULL);

    if(tv1->v == tv2->v)
        return 0;

    t1 = &compareModel->vertices[tv1->v].t;
    t2 = &compareModel->vertices[tv2->v].t;

    absent1 = !TangentFrameUsable(t1);
    absent2 = !TangentFrameUsable(t2);

    if(absent1 || absent2)
        return absent1 ? (absent2 ? 0 : -1) : 1;

    if(t1->v[3] > t2->v[3])
        return 1;
    if(t1->v[3] < t2->v[3])
        return -1;

    for(i = 0; i < 3; i++) {
        if(t1->v[i] > t2->v[i])
            return 1;
        if(t1->v[i] < t2->v[i])
            return -1;
    }

    return 0;
}

/*
 * Compare temp vertices by Material, X,Y,Z,U,V Normal
 */

static int BR_CALLBACK TVCompare_MXYZUVN(const void *p1, const void *p2)
{
    const struct prep_vertex *tv1 = *(struct prep_vertex **)p1;
    const struct prep_vertex *tv2 = *(struct prep_vertex **)p2;
    struct br_vertex         *v1, *v2;
    int                       i;

    ASSERT(compareModel != NULL);

    /*
     * Compare material by the same key the faces are grouped by, so a vertex
     * group's position matches its face group's (see FacesCompare).
     */
    if(face_group_key[tv1->f] > face_group_key[tv2->f])
        return 1;
    if(face_group_key[tv1->f] < face_group_key[tv2->f])
        return -1;

    if(tv1->v != tv2->v) {
        v1 = compareModel->vertices + tv1->v;
        v2 = compareModel->vertices + tv2->v;

        /*
         * Compare X,Y,Z
         */
        for(i = 0; i < 3; i++) {
            if(v1->p.v[i] > v2->p.v[i])
                return 1;
            if(v1->p.v[i] < v2->p.v[i])
                return -1;
        }

        /*
         * Compare U,V
         */
        for(i = 0; i < 2; i++) {
            if(v1->map.v[i] > v2->map.v[i])
                return 1;
            if(v1->map.v[i] < v2->map.v[i])
                return -1;
        }
    }

    /*
     * Compare Normal
     */
    for(i = 0; i < 3; i++) {
        if(tv1->n.v[i] > tv2->n.v[i])
            return 1;
        if(tv1->n.v[i] < tv2->n.v[i])
            return -1;
    }

    return 0;
}

/*
 * Compare temp vertices by Material, X,Y,Z,U,V Normal and supplied Tangent
 *
 * TVCompare_MXYZUVN and then the tangent, so that a frame only splits vertices the fields above
 * would have welded. Only a model that supplies its tangents uses it, and BR_MODF_DONT_WELD needs no
 * such variant: there a source vertex is one prepared vertex, its tangent included.
 */
static int BR_CALLBACK TVCompare_MXYZUVNT(const void *p1, const void *p2)
{
    int c = TVCompare_MXYZUVN(p1, p2);

    return c != 0 ? c : TVCompare_Tangent(p1, p2);
}

/*
 * Compare temp vertices by material, vertex pointer, Normal
 */
static int BR_CALLBACK TVCompare_MVN(const void *p1, const void *p2)
{
    const struct prep_vertex *tv1 = *(struct prep_vertex **)p1;
    const struct prep_vertex *tv2 = *(struct prep_vertex **)p2;
    int                       i;

    ASSERT(compareModel != NULL);

    /*
     * Compare Material by the same key the faces are grouped by, so a vertex
     * group's position matches its face group's (see FacesCompare).
     */
    if(face_group_key[tv1->f] > face_group_key[tv2->f])
        return 1;
    if(face_group_key[tv1->f] < face_group_key[tv2->f])
        return -1;

    if(tv1->v > tv2->v)
        return 1;
    if(tv1->v < tv2->v)
        return -1;

    /*
     * Compare Normal
     */
    for(i = 0; i < 3; i++) {
        if(tv1->n.v[i] > tv2->n.v[i])
            return 1;
        if(tv1->n.v[i] < tv2->n.v[i])
            return -1;
    }

    return 0;
}

/*
 * Convert a scalar to a fraction, clamping the result to the range (-1,1]
 */
br_fraction BrScalarToFractionClamp(br_scalar s)
{
    if(s <= BR_SCALAR(-1.0))
        return BR_FRACTION(-1.0) + BR_SCALAR_EPSILON;
    else if(s >= BR_SCALAR(1.0))
        return BR_FRACTION(1.0);
    else
        return BrScalarToFraction(s);
}

/*
 * Fill in face normals for all faces
 */
static void PrepareFaceNormals(br_model *model)
{
    br_vertex *vertices = model->vertices;
    br_vector4 v4;
    br_face   *fp;
    int        f;

    ASSERT(model->faces && model->vertices);

    fp = model->faces;
    for(f = 0; f < model->nfaces; f++, fp++) {

        BrPlaneEquation(&v4, &vertices[fp->vertices[0]].p, &vertices[fp->vertices[1]].p, &vertices[fp->vertices[2]].p);

        fp->n.v[0] = BrScalarToFractionClamp(v4.v[0]);
        fp->n.v[1] = BrScalarToFractionClamp(v4.v[1]);
        fp->n.v[2] = BrScalarToFractionClamp(v4.v[2]);
        fp->d      = v4.v[3];
    }
}

/*
 * Given a group of temp_vertices that are deemed to be co-incident,
 * accumulate the normals for each vertex by adding all
 * other normals from faces that share at least 1 smoothing group
 */
static void Smoothing(br_model *model, br_scalar crease_limit, struct prep_vertex **start, struct prep_vertex **end)
{
    struct prep_vertex **outer, **inner;

    for(outer = start; outer < end; outer++) {
        for(inner = start; inner < end; inner++) {
            if((inner == outer) || (model->faces[(*outer)->f].smoothing & model->faces[(*inner)->f].smoothing)) {
                BrVector3AccumulateF(&(*outer)->n, &model->faces[(*inner)->f].n);
            }
        }
    }
}

/*
 * Similar as above, but also applies a crease angle between faces
 */
static void SmoothingCreased(br_model *model, br_scalar crease_limit, struct prep_vertex **start, struct prep_vertex **end)
{
    br_vector3           o_n;
    struct prep_vertex **outer, **inner;

    for(outer = start; outer < end; outer++) {
        BrVector3CopyF(&o_n, &model->faces[(*outer)->f].n);
        for(inner = start; inner < end; inner++) {
            if((inner == outer) || ((model->faces[(*outer)->f].smoothing & model->faces[(*inner)->f].smoothing) &&
                                    BrFVector3Dot(&model->faces[(*inner)->f].n, &o_n) > crease_limit)) {
                BrVector3AccumulateF(&(*outer)->n, &model->faces[(*inner)->f].n);
            }
        }
    }
}

/*
 * Copies info. from a br_vertex to fmt_vertex
 */
static void CopyVertex(struct v11group *group, int v, struct prep_vertex *src, br_model *model)
{
    br_vertex *srcv = model->vertices + src->v;
    br_vector3 temp;

    group->position[v].v[0] = srcv->p.v[0] - model->pivot.v[0];
    group->position[v].v[1] = srcv->p.v[1] - model->pivot.v[1];
    group->position[v].v[2] = srcv->p.v[2] - model->pivot.v[2];

    group->map[v] = srcv->map;

    BrVector3Normalise(&group->normal[v], &src->n);

    /*
     * The light result is four bytes: red, green, blue and the pre-light lighting
     * index. They travel in separate channels here - the colour's fourth byte is
     * alpha, which a prepared model does not have and which the geometry formats
     * read as one - so the index gets its own array.
     */
    group->vertex_colours[v] = BR_COLOUR_RGBA(srcv->red, srcv->grn, srcv->blu, 255);
    group->vertex_index[v]   = srcv->index;

    group->vertex_user[v] = src->v;
}

/*
 * Copies info. from a br_face to v11face
 */
static void CopyFace(struct v11group *group, int f, br_face *src, br_model *model)
{
    group->vertex_numbers[f].v[0] = src->vertices[0];
    group->vertex_numbers[f].v[1] = src->vertices[1];
    group->vertex_numbers[f].v[2] = src->vertices[2];

    group->face_colours[f] = BR_COLOUR_RGBA(src->red, src->grn, src->blu, src->index);

    group->eqn[f].v[0] = BrFractionToScalar(src->n.v[0]);
    group->eqn[f].v[1] = BrFractionToScalar(src->n.v[1]);
    group->eqn[f].v[2] = BrFractionToScalar(src->n.v[2]);
    group->eqn[f].v[3] = src->d;

    group->face_flags[f] = src->flags;

    group->face_user[f] = src - model->faces;
}

/*
 * Convert user's face+vertex meshes into internal face & vertex meshes
 */
static void PrepareGroups(br_model *model)
{
    br_qsort_cbfn *vertex_compare_smoothing;
    br_qsort_cbfn *vertex_compare_groups;
    void (*smoothing_fn)(br_model *, br_scalar, struct prep_vertex **, struct prep_vertex **);
    br_size_t           block_size;
    struct prep_vertex *temp_verts, *gtvp, **sorted_vertices;
    struct br_face     *fp;
    struct br_vertex   *vp;
    int                 g, f, v, i, k, ntemps, count, nf, nv, ng, old_count;
    br_scalar           crease_limit;
    struct v11model    *v11m;
    struct v11group    *v11g;
    //	struct v11face *v11f;
    br_vector3_u16 *vertex_numbers;
    br_vector3_u16 *edges;
    br_vector4     *eqn;
    //	struct fmt_vertex *v11v;
    br_vector3 *position;
    br_vector2 *map;
    br_vector3 *normal;
    br_vector4 *tangent;
    br_fvector3 last_n;

    br_colour       *v11fcolours, *v11vcolours;
    br_uint_8       *v11vindex;
    br_uint_16      *v11fuser, *v11vuser;
    br_uint_8       *v11fflags;
    struct br_face **sorted_faces;
    char            *cp;

    /*
     * Select sorting functions. When the caller supplies tangents they are part of a vertex's
     * identity, so a differing frame - or a frame against none at all - splits a vertex that
     * position, mapping and normal would weld; see TVCompare_MXYZUVNT.
     */
    if(model->flags & BR_MODF_DONT_WELD) {
        vertex_compare_smoothing = TVCompare_XYZ;
        vertex_compare_groups    = TVCompare_MVN;
    } else {
        vertex_compare_smoothing = TVCompare_XYZ;
        vertex_compare_groups    = (model->flags & BR_MODF_CUSTOM_TANGENTS) ? TVCompare_MXYZUVNT : TVCompare_MXYZUVN;
    }

    /*
     * Select function for smoothing
     */
    if(model->flags & BR_MODF_CREASE) {
        crease_limit = BR_COS(model->crease_angle);
        smoothing_fn = SmoothingCreased;
    } else {
        crease_limit = BR_SCALAR(0.0);
        smoothing_fn = Smoothing;
    }

    /*
     * XXX HACK
     * Use static varable to tell qsort functions which model to use
     */
    compareModel = model;

    /*
     * Create a per face vertex table, and a table of pointers
     * to each element, which is then sorted in various ways
     *
     */
    ntemps = model->nfaces * 3;

    block_size = ntemps * (sizeof(*temp_verts) + sizeof(*sorted_vertices)) + model->nfaces * (sizeof(*sorted_faces) + sizeof(*face_group_key));
    temp_verts = BrScratchAllocate(block_size);

    BrMemSet(temp_verts, 0, block_size);

    sorted_vertices = (struct prep_vertex **)(temp_verts + ntemps);
    sorted_faces    = (struct br_face **)(sorted_vertices + ntemps);
    face_group_key  = (br_uint_32 *)(sorted_faces + model->nfaces);

    gtvp = temp_verts;
    for(i = 0, f = 0, fp = model->faces; f < model->nfaces; f++, fp++) {
        sorted_faces[f] = fp;
        for(v = 0; v < 3; v++, i++, gtvp++) {

            ASSERT(gtvp < temp_verts + model->nfaces * 3);

            if(model->flags & BR_MODF_CUSTOM_NORMALS) {
                gtvp->n.v[0] = BrFractionToScalar(model->vertices[fp->vertices[v]].n.v[0]);
                gtvp->n.v[1] = BrFractionToScalar(model->vertices[fp->vertices[v]].n.v[1]);
                gtvp->n.v[2] = BrFractionToScalar(model->vertices[fp->vertices[v]].n.v[2]);
            }

            gtvp->v = fp->vertices[v];
            gtvp->f = f;

            sorted_vertices[i] = gtvp;
        }

        /*
         * Faces that are not in any smoothing group smooth with all
         * other faces
         */
        if(fp->smoothing == 0)
            fp->smoothing = (br_uint_16)~0;
    }

    ASSERT(i == ntemps);
    ASSERT(gtvp == temp_verts + ntemps);

    /*
     * Group face pointers by material, key each group by the first face that
     * uses its material, then order the groups by that key: the first sort
     * brings a material's faces together so the first use can be found, the
     * second puts the groups in that order (see FacesCompare).
     */
    BrQsort(sorted_faces, model->nfaces, sizeof(*sorted_faces), FacesCompareMaterial);

    for(f = 0; f < model->nfaces;) {
        br_uint_32 first = (br_uint_32)model->nfaces;

        for(g = f; g < model->nfaces && sorted_faces[g]->material == sorted_faces[f]->material; g++) {
            br_uint_32 idx = (br_uint_32)(sorted_faces[g] - model->faces);

            if(idx < first)
                first = idx;
        }

        for(k = f; k < g; k++)
            face_group_key[sorted_faces[k] - model->faces] = first;

        f = g;
    }

    BrQsort(sorted_faces, model->nfaces, sizeof(*sorted_faces), FacesCompare);

    /*
     * Propagate normals based on smoothing groups (and creasing)
     */
    if(!(model->flags & BR_MODF_CUSTOM_NORMALS)) {

        BrQsort(sorted_vertices, ntemps, sizeof(*sorted_vertices), vertex_compare_smoothing);

        for(v = 0, i = 0; v < ntemps - 1; v++) {

            if(vertex_compare_smoothing(sorted_vertices + v, sorted_vertices + v + 1)) {
                /*
                 * Process a group of vertices
                 */
                smoothing_fn(model, crease_limit, sorted_vertices + i, sorted_vertices + v + 1);
                i = v + 1;
            }
        }

        smoothing_fn(model, crease_limit, sorted_vertices + i, sorted_vertices + ntemps);
    }

    /*
     * Resort temp. vertices into groups
     */
    BrQsort(sorted_vertices, ntemps, sizeof(*sorted_vertices), vertex_compare_groups);

    /*
     * Count distinct vertices in model
     */
    for(v = 0, nv = 1; v < ntemps - 1; v++)
        if(vertex_compare_groups(sorted_vertices + v, sorted_vertices + v + 1))
            nv++;

    /*
     * Count groups
     */
    for(f = 1, ng = 1; f < model->nfaces; f++)
        if(sorted_faces[f]->material != sorted_faces[f - 1]->material)
            ng++;

    /*
     * Prepared data will have same number of faces as input
     */
    nf = model->nfaces;

    /*
     * Allocate prepared data area
     */
    block_size = PREP_ALIGN(sizeof(struct v11model)) + PREP_ALIGN(ng * sizeof(struct v11group)) +

                 PREP_ALIGN(nf * sizeof(*v11g->vertex_numbers)) + PREP_ALIGN(nf * sizeof(*v11g->edges)) + PREP_ALIGN(nf * sizeof(*v11g->eqn)) +

                 PREP_ALIGN(nv * sizeof(*v11g->position)) + PREP_ALIGN(nv * sizeof(*v11g->map)) + PREP_ALIGN(nv * sizeof(*v11g->normal)) +
                 PREP_ALIGN(nv * sizeof(*v11g->tangent)) +

                 PREP_ALIGN(nf * sizeof(br_colour)) + PREP_ALIGN(nv * sizeof(br_colour)) + PREP_ALIGN(nv * sizeof(br_uint_8)) +
                 PREP_ALIGN(nf * sizeof(br_uint_8)) + nv * sizeof(br_int_16) + nf * sizeof(br_int_16);

    if(model->prepared && block_size > ((struct v11model *)(model->prepared))->size) {
        BrResFree(model->prepared);
        model->prepared = NULL;
    }

    if(model->prepared == NULL) {
        model->prepared                              = BrResAllocate(model, block_size, BR_MEMORY_PREPARED_MODEL);
        ((struct v11model *)(model->prepared))->size = block_size;
    }

    cp = model->prepared;

    v11m = (void *)cp;
    cp += PREP_ALIGN(sizeof(struct v11model));
    v11g = (void *)cp;
    cp += PREP_ALIGN(ng * sizeof(struct v11group));

    //	v11f = (void *)cp; cp+= PREP_ALIGN(nf * sizeof(struct v11face));
    vertex_numbers = (void *)cp;
    cp += PREP_ALIGN(nf * sizeof(*v11g->vertex_numbers));
    edges = (void *)cp;
    cp += PREP_ALIGN(nf * sizeof(*v11g->edges));
    eqn = (void *)cp;
    cp += PREP_ALIGN(nf * sizeof(*v11g->eqn));

    //	v11v = (void *)cp; cp+= PREP_ALIGN(nv * sizeof(struct fmt_vertex));
    position = (void *)cp;
    cp += PREP_ALIGN(nv * sizeof(*v11g->position));
    map = (void *)cp;
    cp += PREP_ALIGN(nv * sizeof(*v11g->map));
    normal = (void *)cp;
    cp += PREP_ALIGN(nv * sizeof(*v11g->normal));
    tangent = (void *)cp;
    cp += PREP_ALIGN(nv * sizeof(*v11g->tangent));

    v11vcolours = (void *)cp;
    cp += PREP_ALIGN(nv * sizeof(br_colour));
    v11vindex = (void *)cp;
    cp += PREP_ALIGN(nv * sizeof(br_uint_8));
    v11fcolours = (void *)cp;
    cp += PREP_ALIGN(nf * sizeof(br_colour));

    v11fflags = (void *)cp;
    cp += PREP_ALIGN(nf * sizeof(br_uint_8));

    v11vuser = (void *)cp;
    cp += nv * sizeof(br_uint_16);
    v11fuser = (void *)cp;
    cp += nf * sizeof(br_uint_16);

    v11m->groups  = v11g;
    v11m->ngroups = ng;

    /*
     * Build prepared data
     */

    /*
     * Group Faces
     */
    //	v11g[0].faces = v11f;
    v11g[0].vertex_numbers = vertex_numbers;
    v11g[0].edges          = edges;
    v11g[0].eqn            = eqn;

    v11g[0].face_colours = v11fcolours;
    v11g[0].face_user    = v11fuser;

    v11g[0].face_flags = v11fflags;

    v11g[0].stored = sorted_faces[0]->material ? sorted_faces[0]->material->stored : NULL;
    v11g[0].nfaces = 0;

    for(f = 0, g = 0; f < model->nfaces - 1; f++) {

        CopyFace(v11g + g, v11g[g].nfaces, sorted_faces[f], model);
        v11g[g].nfaces++;

        if(sorted_faces[f]->material != sorted_faces[f + 1]->material) {
            g++;
            //    		v11g[g].faces = v11f+f+1;
            v11g[g].vertex_numbers = vertex_numbers + f + 1;
            v11g[g].edges          = edges + f + 1;
            v11g[g].eqn            = eqn + f + 1;

            v11g[g].face_colours = v11fcolours + f + 1;
            v11g[g].face_user    = v11fuser + f + 1;
            v11g[g].face_flags   = v11fflags + f + 1;

            v11g[g].stored = sorted_faces[f + 1]->material ? sorted_faces[f + 1]->material->stored : NULL;
            v11g[g].nfaces = 0;
        }
    }

    CopyFace(v11g + g, v11g[g].nfaces, sorted_faces[f], model);
    v11g[g].nfaces++;

    /*
     * Group Vertices
     */
    //	v11g[0].vertices = v11v;
    v11g[0].position = position;
    v11g[0].map      = map;
    v11g[0].normal   = normal;
    v11g[0].tangent  = tangent;

    v11g[0].vertex_colours = v11vcolours;
    v11g[0].vertex_index   = v11vindex;
    v11g[0].vertex_user    = v11vuser;

    v11g[0].nvertices = 1;
    CopyVertex(v11g, 0, sorted_vertices[0], model);

    if(model->flags & BR_MODF_UPDATEABLE) {

        last_n.v[0] = BrScalarToFractionClamp(v11g[0].normal[0].v[0]);
        last_n.v[1] = BrScalarToFractionClamp(v11g[0].normal[0].v[1]);
        last_n.v[2] = BrScalarToFractionClamp(v11g[0].normal[0].v[2]);

        model->vertices[sorted_vertices[0]->v].n = last_n;
    }

    for(v = 0, g = 0, count = 0; v < ntemps - 1; v++) {

        if(model->faces[sorted_vertices[v]->f].material != model->faces[sorted_vertices[v + 1]->f].material) {
            g++;
            //			v11g[g].vertices = v11v+count+1;
            v11g[g].position = position + count + 1;
            v11g[g].map      = map + count + 1;
            v11g[g].normal   = normal + count + 1;
            v11g[g].tangent  = tangent + count + 1;

            v11g[g].vertex_colours = v11vcolours + count + 1;
            v11g[g].vertex_index   = v11vindex + count + 1;
            v11g[g].vertex_user    = v11vuser + count + 1;
            v11g[g].nvertices      = 0;
        }

        old_count = count;
        if(vertex_compare_groups(sorted_vertices + v, sorted_vertices + v + 1)) {

            count++;
            sorted_vertices[v]->v = count;
            CopyVertex(v11g + g, v11g[g].nvertices, sorted_vertices[v + 1], model);

            if(model->flags & BR_MODF_UPDATEABLE) {

                last_n.v[0] = BrScalarToFractionClamp(v11g[g].normal[v11g[g].nvertices].v[0]);
                last_n.v[1] = BrScalarToFractionClamp(v11g[g].normal[v11g[g].nvertices].v[1]);
                last_n.v[2] = BrScalarToFractionClamp(v11g[g].normal[v11g[g].nvertices].v[2]);
            }

            v11g[g].nvertices++;
        }

        if(model->flags & BR_MODF_UPDATEABLE)
            model->vertices[sorted_vertices[v + 1]->v].n = last_n;

        sorted_vertices[v]->v = old_count;
    }

    sorted_vertices[v]->v = count;

    /*
     * Attach Faces to vertices
     */
    for(g = 0; g < ng; g++) {
        for(f = 0; f < v11g[g].nfaces; f++) {
            i = v11g[g].position - position;
            v = v11g[g].face_user[f] * 3;

            v11g[g].vertex_numbers[f].v[0] = temp_verts[v + 0].v - i;
            v11g[g].vertex_numbers[f].v[1] = temp_verts[v + 1].v - i;
            v11g[g].vertex_numbers[f].v[2] = temp_verts[v + 2].v - i;
        }
    }

    /*
     * Release scratchpad
     */
    BrScratchFree(temp_verts);
}

/*
 * Tangent frames
 *
 * Every prepared vertex gets a frame for its mapping's +U direction: the tangent in x, y and z,
 * and the handedness sign of the bitangent in w (see br_vertex::t). The frames are MikkTSpace's,
 * because its welding and its per-vertex average are what a glTF primitive without a TANGENT is
 * expected to get; a frame of our own would agree with it only by accident.
 *
 * A prepared vertex is one welding class to MikkTSpace - it welds on the same position, normal and
 * mapping - but it is not one tangent space: the 4-rule grouping that averages a tangent space splits
 * on orientation, so two corners naming one prepared vertex can be handed different frames. A
 * mirrored UV chart is ordinary authoring and does it: two consistently wound triangles can share a
 * vertex whose UV orientation is opposite. So a corner's result is collected rather than written
 * straight into its vertex, and the vertex takes the frame its corners agree on; where they disagree
 * it keeps w = 0, which the shaders read as "no frame" and replace with one derived from the mapping.
 * Splitting such a vertex is the proper fix, and it needs the generator's welding class to be per
 * corner rather than per vertex.
 *
 * They are not written back to br_vertex.t, as generated normals are not written back to n. A
 * group whose tangents the caller supplied keeps them instead (GroupTangentsSupplied), which is
 * decided per group, so a model may carry them on some of its primitives only.
 */

static br_boolean TangentVectorFinite(const br_vector3 *v)
{
    return TangentFinite(v->v[0]) && TangentFinite(v->v[1]) && TangentFinite(v->v[2]);
}

/*
 * Turn a tangent into the vertex's frame: make it perpendicular to the vertex normal (Gram-
 * Schmidt) and unit length. The frame a shader builds from it, mat3(t, cross(n, t) * w, n), is
 * orthonormal only when t is. A vertex with no usable normal, or a tangent that collapses onto it,
 * gets no frame at all and keeps w = 0.
 */
static br_boolean ProjectTangent(br_vector3 *t, const br_vector3 *normal, const br_vector3 *tangent)
{
    br_vector3 n;
    br_scalar  d;

    if(!TangentVectorFinite(normal))
        return BR_FALSE;

    if(!BrVector3Normalise0(&n, normal))
        return BR_FALSE;

    d = BrVector3Dot(&n, tangent);

    t->v[0] = tangent->v[0] - n.v[0] * d;
    t->v[1] = tangent->v[1] - n.v[1] * d;
    t->v[2] = tangent->v[2] - n.v[2] * d;

    if(!BrVector3Normalise0(t, t))
        return BR_FALSE;

    return TangentVectorFinite(t);
}

/*
 * Whether a group's tangents come from the caller rather than from this pass: the model marks its
 * tangents as supplied, and at least one of the vertices the group's faces reference carries one.
 * It is all-or-nothing for the group - one supplied tangent makes the group's tangents the
 * caller's - because a model may carry tangents on some of its primitives only, and a primitive
 * with none gets them generated whatever the flag says.
 */
static br_boolean GroupTangentsSupplied(struct v11group *group, br_model *model)
{
    int v;

    if(!(model->flags & BR_MODF_CUSTOM_TANGENTS))
        return BR_FALSE;

    for(v = 0; v < group->nvertices; v++)
        if(model->vertices[group->vertex_user[v]].t.v[3] != BR_FRACTION(0.0))
            return BR_TRUE;

    return BR_FALSE;
}

/*
 * Take a group's frames from the caller's br_vertex.t. A vertex reaches the group through the
 * source vertex the first face that references it names, which is also the answer to welding - a
 * welded vertex carries the tangent of the vertex it was merged into, as it carries its normal. The
 * group comparison includes the supplied tangent (TVCompare_MXYZUVNT), so the source vertices welded
 * into one carry the same frame and the copy loses none of them.
 *
 * The invariant is that a w in br_vertex is exactly -1, +1 or 0, established by the reader that
 * supplied it, so anything else is no sign at all: such a vertex, and one whose tangent does not
 * survive being projected against the vertex normal, is left at w = 0.
 */
static void PrepareSuppliedGroupTangents(struct v11group *group, br_model *model)
{
    br_vector3 t;
    br_scalar  w;
    int        v;

    for(v = 0; v < group->nvertices; v++) {
        br_vertex *srcv = model->vertices + group->vertex_user[v];

        w = BrFractionToScalar(srcv->t.v[3]);

        if(w != BR_SCALAR(1.0) && w != BR_SCALAR(-1.0))
            continue;

        t.v[0] = BrFractionToScalar(srcv->t.v[0]);
        t.v[1] = BrFractionToScalar(srcv->t.v[1]);
        t.v[2] = BrFractionToScalar(srcv->t.v[2]);

        if(!ProjectTangent(&t, group->normal + v, &t))
            continue;

        group->tangent[v].v[0] = t.v[0];
        group->tangent[v].v[1] = t.v[1];
        group->tangent[v].v[2] = t.v[2];
        group->tangent[v].v[3] = w;
    }
}

/*
 * One prepared vertex's frame, as the corners that name it have given it so far: the first frame a
 * corner produced, whether any corner has named the vertex, and whether two of them disagreed.
 */
struct tspace_vertex {
    br_vector4 frame;
    br_boolean assigned;
    br_boolean conflict;
};

/*
 * MikkTSpace addresses a face corner. The user data is the group, whose own arrays are reached
 * through vertex_numbers, and the collected per-vertex results the corners are resolved into.
 */
struct tspace_context {
    const struct v11group *group;
    struct tspace_vertex  *vertices; /* one per prepared vertex */
};

static const struct v11group *TSpaceGroup(const SMikkTSpaceContext *ctx)
{
    return ((const struct tspace_context *)ctx->m_pUserData)->group;
}

static struct tspace_vertex *TSpaceVertices(const SMikkTSpaceContext *ctx)
{
    return ((const struct tspace_context *)ctx->m_pUserData)->vertices;
}

static int TSpaceGetNumFaces(const SMikkTSpaceContext *ctx)
{
    return TSpaceGroup(ctx)->nfaces;
}

static int TSpaceGetNumVerticesOfFace(const SMikkTSpaceContext *ctx, const int iFace)
{
    (void)ctx;
    (void)iFace;

    /* A prepared group holds triangles only: br_face is one, and vertex_numbers is a triple. */
    return 3;
}

static void TSpaceGetPosition(const SMikkTSpaceContext *ctx, float fvPosOut[], const int iFace, const int iVert)
{
    const struct v11group *group = TSpaceGroup(ctx);
    const br_vector3      *p     = group->position + group->vertex_numbers[iFace].v[iVert];

    fvPosOut[0] = BrScalarToFloat(p->v[0]);
    fvPosOut[1] = BrScalarToFloat(p->v[1]);
    fvPosOut[2] = BrScalarToFloat(p->v[2]);
}

static void TSpaceGetNormal(const SMikkTSpaceContext *ctx, float fvNormOut[], const int iFace, const int iVert)
{
    const struct v11group *group = TSpaceGroup(ctx);
    const br_vector3      *n     = group->normal + group->vertex_numbers[iFace].v[iVert];

    fvNormOut[0] = BrScalarToFloat(n->v[0]);
    fvNormOut[1] = BrScalarToFloat(n->v[1]);
    fvNormOut[2] = BrScalarToFloat(n->v[2]);
}

static void TSpaceGetTexCoord(const SMikkTSpaceContext *ctx, float fvTexcOut[], const int iFace, const int iVert)
{
    const struct v11group *group = TSpaceGroup(ctx);
    const br_vector2      *uv    = group->map + group->vertex_numbers[iFace].v[iVert];

    fvTexcOut[0] = BrScalarToFloat(uv->v[0]);
    fvTexcOut[1] = BrScalarToFloat(uv->v[1]);
}

/*
 * Whether one triangle's own UVs have area. The determinant is tested against an epsilon scaled by
 * the longer of its two UV edges, which is the test the shaders make on the UV gradients: a mapping
 * with no area names no direction to project into the tangent plane, and both ends have to agree on
 * which mappings those are. A single-texel mapping fails it, and so does every UV lying on one line.
 */
static br_boolean TSpaceFaceHasArea(const struct v11group *group, int iFace)
{
    const br_vector2 *uv0 = group->map + group->vertex_numbers[iFace].v[0];
    const br_vector2 *uv1 = group->map + group->vertex_numbers[iFace].v[1];
    const br_vector2 *uv2 = group->map + group->vertex_numbers[iFace].v[2];
    br_scalar         du1x, du1y, du2x, du2y, det, len1, len2;

    du1x = uv1->v[0] - uv0->v[0];
    du1y = uv1->v[1] - uv0->v[1];
    du2x = uv2->v[0] - uv0->v[0];
    du2y = uv2->v[1] - uv0->v[1];

    det  = du1x * du2y - du2x * du1y;
    len1 = du1x * du1x + du1y * du1y;
    len2 = du2x * du2x + du2y * du2y;

    return BR_ABS(det) > BR_SCALAR(1e-4) * (len1 > len2 ? len1 : len2) ? BR_TRUE : BR_FALSE;
}

/*
 * MikkTSpace hands back a unit tangent and the sign of the bitangent for one face corner. The
 * corner names the prepared vertex whose frame this is; fSign is +1 or -1, and only a tangent with
 * a direction can carry a sign, so a result that is not finite or has no length is no frame at all,
 * which is w = 0.
 *
 * The result is recorded against its vertex rather than written into it: another corner naming the
 * same vertex may disagree, and that resolution needs both (TSpaceResolveFrames).
 */
static void TSpaceSetSpaceBasic(const SMikkTSpaceContext *ctx, const float fvTangent[], const float fSign, const int iFace, const int iVert)
{
    const struct v11group *group  = TSpaceGroup(ctx);
    struct tspace_vertex  *vertex = TSpaceVertices(ctx) + group->vertex_numbers[iFace].v[iVert];
    br_vector4             frame;
    br_vector3             tan;

    /*
     * MikkTSpace seeds every tangent space with vOs = (1,0,0), vOt = (0,1,0) and bOrient = false, and
     * only overwrites one for a face whose UVs have area, so a corner of a face without area hands
     * back that seed. A seed is not a measurement: its direction is one the mapping does not have,
     * and the sign it carries is the seed's own. Drop the corner instead of recording it, which
     * leaves a vertex no area-bearing face names with the zeroed tangents this pass starts from -
     * w = 0, the shader's own fallback - and leaves a vertex that some area-bearing face names with
     * that face's frame and that face's sign, free of a disagreement from a space that was never
     * written.
     */
    if(!TSpaceFaceHasArea(group, iFace))
        return;

    tan.v[0] = BrFloatToScalar(fvTangent[0]);
    tan.v[1] = BrFloatToScalar(fvTangent[1]);
    tan.v[2] = BrFloatToScalar(fvTangent[2]);

    if(!TangentVectorFinite(&tan) || BrVector3Length(&tan) == BR_SCALAR(0.0)) {
        frame.v[0] = frame.v[1] = frame.v[2] = frame.v[3] = BR_SCALAR(0.0);
    } else {
        frame.v[0] = tan.v[0];
        frame.v[1] = tan.v[1];
        frame.v[2] = tan.v[2];
        frame.v[3] = BrFloatToScalar(fSign);
    }

    if(!vertex->assigned) {
        vertex->frame    = frame;
        vertex->assigned = BR_TRUE;
    } else if(vertex->frame.v[0] != frame.v[0] || vertex->frame.v[1] != frame.v[1] || vertex->frame.v[2] != frame.v[2] ||
              vertex->frame.v[3] != frame.v[3]) {
        vertex->conflict = BR_TRUE;
    }
}

/*
 * Resolve the collected per-corner results into the group. A vertex whose corners agree takes their
 * frame; one whose corners disagree keeps w = 0, so that the shader derives a frame from the mapping
 * rather than one that is wrong for half the triangles that share the vertex. It is the fallback
 * that is already defined, and splitting the vertex - so that each tangent space gets its own - is
 * the fix that is owed.
 */
static void TSpaceResolveFrames(struct v11group *group, const struct tspace_vertex *vertices)
{
    int v;

    for(v = 0; v < group->nvertices; v++) {
        if(!vertices[v].assigned || vertices[v].conflict)
            continue;

        group->tangent[v] = vertices[v].frame;
    }
}

/*
 * Build the frame of every vertex of a group with MikkTSpace. It returns false only for a mesh it
 * cannot start on - no triangles, or an allocation failure - never for geometry it finds
 * degenerate, which it handles. A group whose call fails keeps the zeroed tangents the caller left
 * it with, which is w = 0 everywhere and so the shader's derivative frame; that is a usable model,
 * and it is worth more than aborting the update that was asked for.
 */
static void PrepareGeneratedGroupTangents(struct v11group *group, br_model *model, int group_index)
{
    struct tspace_context ctx_data;
    SMikkTSpaceInterface  iface;
    SMikkTSpaceContext    ctx;

    /*
     * A frame is resolved per prepared vertex, so the corners' results are collected first. Zeroed
     * means "no corner has named this vertex", and a vertex no corner names keeps the w = 0 that
     * PrepareGroupTangents left it.
     */
    ctx_data.group    = group;
    ctx_data.vertices = BrMemAllocate(group->nvertices * sizeof(*ctx_data.vertices), BR_MEMORY_SCRATCH);

    if(ctx_data.vertices == NULL) {
        BrLogWarn("V1DB", "model \"%s\": group %d has no tangents (no room for a result per vertex); its vertices keep w = 0",
                  model->identifier ? model->identifier : "(unnamed)", group_index);
        return;
    }

    BrMemSet(ctx_data.vertices, 0, group->nvertices * sizeof(*ctx_data.vertices));

    iface.m_getNumFaces          = TSpaceGetNumFaces;
    iface.m_getNumVerticesOfFace = TSpaceGetNumVerticesOfFace;
    iface.m_getPosition          = TSpaceGetPosition;
    iface.m_getNormal            = TSpaceGetNormal;
    iface.m_getTexCoord          = TSpaceGetTexCoord;
    iface.m_setTSpace            = NULL;
    iface.m_setTSpaceBasic       = TSpaceSetSpaceBasic;

    ctx.m_pInterface = &iface;
    ctx.m_pUserData  = &ctx_data;

    if(!genTangSpaceDefault(&ctx))
        BrLogWarn("V1DB", "model \"%s\": group %d has no tangents (MikkTSpace could not build them); its vertices keep w = 0",
                  model->identifier ? model->identifier : "(unnamed)", group_index);
    else
        TSpaceResolveFrames(group, ctx_data.vertices);

    BrMemFree(ctx_data.vertices);
}

static void PrepareGroupTangents(struct v11group *group, br_model *model, int group_index)
{
    /*
     * The prepared block is reused when BrModelUpdate finds it big enough, so the tangents are
     * cleared here rather than assumed to be zero.
     */
    BrMemSet(group->tangent, 0, group->nvertices * sizeof(*group->tangent));

    if(GroupTangentsSupplied(group, model))
        PrepareSuppliedGroupTangents(group, model);
    else
        PrepareGeneratedGroupTangents(group, model, group_index);
}

/*
 * Build the tangent frame of every vertex of every prepared group.
 */
static void PrepareTangents(br_model *model, struct v11model *v11m)
{
    int g;

    for(g = 0; g < v11m->ngroups; g++)
        PrepareGroupTangents(v11m->groups + g, model, g);
}

/*
 * Find bounding radius of model
 */
static void PrepareBoundingRadius(br_model *model)
{
    float      d, max = 0.0F;
    int        v;
    br_vertex *vp;

    for(v = 0, vp = model->vertices; v < model->nvertices; v++, vp++) {
        d = BrScalarToFloat(vp->p.v[0]) * BrScalarToFloat(vp->p.v[0]) + BrScalarToFloat(vp->p.v[1]) * BrScalarToFloat(vp->p.v[1]) +
            BrScalarToFloat(vp->p.v[2]) * BrScalarToFloat(vp->p.v[2]);

        if(d > max)
            max = d;
    }

    model->radius = BrFloatToScalar(BrFloatSqrt(max));
}

static br_scalar PrepareCentredBoundingRadius(br_model *model, const br_vector3 *centre)
{
    float      d, max = 0.0F;
    int        v;
    br_vertex *vp;
    float      rp[3];

    for(v = 0, vp = model->vertices; v < model->nvertices; v++, vp++) {

        rp[0] = BrScalarToFloat(vp->p.v[0]) - BrScalarToFloat(centre->v[0]);
        rp[1] = BrScalarToFloat(vp->p.v[1]) - BrScalarToFloat(centre->v[1]);
        rp[2] = BrScalarToFloat(vp->p.v[2]) - BrScalarToFloat(centre->v[2]);

        d = rp[0] * rp[0] + rp[1] * rp[1] + rp[2] * rp[2];

        if(d > max)
            max = d;
    }

    return BrFloatToScalar(BrFloatSqrt(max));
}

/*
 * Find bounding box of model
 */
static void PrepareBoundingBox(br_model *model)
{
    int        axis, v;
    br_vertex *vp;
    br_scalar  x;

    /*
     * Initialise bounding box to first vertex
     */
    for(axis = 0; axis < 3; axis++)
        model->bounds.min.v[axis] = model->bounds.max.v[axis] = model->vertices[0].p.v[axis];

    /*
     * Expand bounding box with remaining vertices
     */
    for(v = 1, vp = model->vertices + 1; v < model->nvertices; v++, vp++) {
        for(axis = 0; axis < 3; axis++) {

            x = vp->p.v[axis];

            if(x > model->bounds.max.v[axis])
                model->bounds.max.v[axis] = x;

            if(x < model->bounds.min.v[axis])
                model->bounds.min.v[axis] = x;
        }
    }
}

void RegenerateFaceNormals(struct v11model *v11m)
{
    int g, f;
    //	struct v11face *fp;
    br_vector4     *eqn;
    br_vector3_u16 *vertex_numbers;

    for(g = 0; g < v11m->ngroups; g++) {
        eqn            = v11m->groups[g].eqn;
        vertex_numbers = v11m->groups[g].vertex_numbers;
        for(f = 0; f < v11m->groups[g].nfaces; f++, eqn++, vertex_numbers++) {

            BrPlaneEquation(eqn, &v11m->groups[g].position[vertex_numbers->v[0]], &v11m->groups[g].position[vertex_numbers->v[1]],
                            &v11m->groups[g].position[vertex_numbers->v[2]]);
        }
    }
}

static void GenerateStoredModel(br_model *model)
{
    br_error                   r;
    struct br_geometry_stored *sg;
    br_boolean                 b;
    br_token_value             tv[] = {
        {.t = BRT_CAN_SHARE_B, {.b = BR_TRUE}},
        {.t = BR_NULL_TOKEN},
    };

    /*
     * Release any existing stored object
     */
    if(model->stored) {
        ObjectFree(model->stored);
        model->stored = NULL;
    }

    /*
     * Try and generate a stored version of the model (as faces)
     */
    r = GeometryV1ModelStoredNew(v1db.format_model, v1db.renderer, &sg, model->prepared, BRT_TRIANGLE, tv);

    if((r == BRE_OK) && (sg != NULL)) {
        /*
         * It worked, remember the pointer
         */
        model->stored = sg;

        /*
         * If the resulting buffer does not share any of the prepared data, ditch it
         */
        r = ObjectQuery(sg, &b, BRT_SHARED_B);

        if(r == BRE_OK && b == BR_FALSE) {
            BrResFree(model->prepared);
            model->prepared = NULL;
        }
    }
}

void BR_PUBLIC_ENTRY BrModelUpdate(br_model *model, br_uint_16 flags)
{
    int              g, f, v;
    struct v11model *v11m;
    //	struct fmt_vertex *fvp;
    br_vector3 *position;
    br_vector2 *map;
    br_vector3 *normal;
    br_vector4 *eqn;
    br_face    *fp;
    br_vertex  *vp;

    br_vector3 centre;
    br_scalar  centred_radius;
    br_bounds3 old_bounds;
    br_boolean centre_valid = BR_FALSE;
    br_boolean stored_only  = BR_FALSE;

    /*
     * Do not do anything if model is marked as being pre-prepared
     */
    if(model->flags & BR_MODF_PREPREPARED)
        return;

    /*
     * Choke if model has no faces or vertices
     */
    if(model->faces == NULL || model->vertices == NULL)
        BR_FAILURE1("BrModelUpdate: model has no faces or vertices (%s)", model->identifier ? model->identifier : "<NULL>");

    v11m = model->prepared;
    if(v11m) {
        // initialise the centre and radius to the old centre and radius
        centre         = v11m->centre;
        centred_radius = v11m->centred_radius;
        centre_valid   = BR_TRUE; // assume the old radius is either correct or will be overwritten with a correct value
    }

    /*
     * Re-copy the vertices if the pivot has moved
     */
    if(flags & BR_MODU_PIVOT)
        flags |= BR_MODU_VERTEX_POSITIONS;

    /*
     * Backwards compatibility
     */
    if(model->flags & (BR_MODF_GENERATE_TAGS | BR_MODF_KEEP_ORIGINAL)) {
        model->flags |= BR_MODF_UPDATEABLE;
    }

    /*
     * Bounds
     *
     */
    if(!(model->flags & BR_MODF_CUSTOM_BOUNDS) && (flags & (BR_MODU_VERTICES | BR_MODU_VERTEX_POSITIONS))) {
        PrepareBoundingRadius(model);
        PrepareBoundingBox(model);
        // use the average of the bounds as an approximation to the centre of the model (that gives the minimal bounding
        // radius)
        centre.v[0]    = BR_CONST_DIV(model->bounds.min.v[0] + model->bounds.max.v[0], 2);
        centre.v[1]    = BR_CONST_DIV(model->bounds.min.v[1] + model->bounds.max.v[1], 2);
        centre.v[2]    = BR_CONST_DIV(model->bounds.min.v[2] + model->bounds.max.v[2], 2);
        centred_radius = PrepareCentredBoundingRadius(model, &centre);
        centre_valid   = BR_TRUE;
    } else if((model->flags & BR_MODF_CUSTOM_BOUNDS) && (flags & (BR_MODU_VERTICES | BR_MODU_VERTEX_POSITIONS))) {
        old_bounds = model->bounds;
        PrepareBoundingBox(model);
        // use the average of the bounds as an approximation to the centre of the model (that gives the minimal bounding
        // radius)
        centre.v[0]    = BR_CONST_DIV(model->bounds.min.v[0] + model->bounds.max.v[0], 2);
        centre.v[1]    = BR_CONST_DIV(model->bounds.min.v[1] + model->bounds.max.v[1], 2);
        centre.v[2]    = BR_CONST_DIV(model->bounds.min.v[2] + model->bounds.max.v[2], 2);
        model->bounds  = old_bounds;
        centred_radius = PrepareCentredBoundingRadius(model, &centre);
        centre_valid   = BR_TRUE;
    }

    /*
     * A position update needs a full prepare. The prepared vertex set is derived
     * from the positions and the normals - the welding compares positions
     * (TVCompare_XYZ) and the vertex deduplication keys on the normal
     * (TVCompare_MVN) - so moving vertices can invalidate the structure itself,
     * not just the normal values.
     */
    br_boolean positions_reprepare = (flags & BR_MODU_VERTEX_POSITIONS) && !(model->flags & BR_MODF_CUSTOM_NORMALS);

    /*
     * A tangent update needs one when the tangents are the caller's and welding is on. A supplied
     * tangent is part of a vertex's identity (TVCompare_MXYZUVNT), so the groups an incremental
     * update transcribes into were welded under the frames the model held before it: two source
     * vertices that were identical then share one prepared vertex, whose vertex_user names one of
     * them, and PrepareSuppliedGroupTangents copies that one - the other's new frame is dropped.
     * Generated tangents take no part in identity, and a DONT_WELD model never merged two source
     * vertices, so both keep the incremental path, which exists to be cheaper than the model
     * rebuild this costs a streaming caller.
     */
    br_boolean tangents_reprepare = (flags & BR_MODU_VERTEX_TANGENTS) && (model->flags & BR_MODF_CUSTOM_TANGENTS) &&
                                    !(model->flags & BR_MODF_DONT_WELD);

    /*
     * Catch internal update - just look up new material stored pointers
     */
    if(flags & _BR_MODU_RESERVED && !(model->flags & BR_MODF_USED_PREPARED_USER)) {

        v11m = model->prepared;

        for(g = 0; g < v11m->ngroups; g++) {

            ASSERT(v11m->groups[g].face_user[0] < model->nfaces);

            fp = model->faces + v11m->groups[g].face_user[0];

            v11m->groups[g].stored = fp->material != NULL ? fp->material->stored : NULL;
        }

        /*
         * See if the only thing needed is to copy new parts over
         */
    } else if(model->prepared && !positions_reprepare && !tangents_reprepare &&
              !(flags & ~(MODU_VERTEX_COPY_FLAGS | MODU_FACE_COPY_FLAGS)) && !(model->flags & BR_MODF_USED_PREPARED_USER)) {

        v11m = model->prepared;

        /*
         * Transcribe any vertex info
         */
        if(model->vertices && (flags & MODU_VERTEX_COPY_FLAGS)) {
            for(g = 0; g < v11m->ngroups; g++) {
                for(v = 0; v < v11m->groups[g].nvertices; v++) {
                    //					fvp = v11m->groups[g].vertices+v;
                    position = v11m->groups[g].position + v;
                    normal   = v11m->groups[g].normal + v;
                    map      = v11m->groups[g].map + v;

                    ASSERT(v11m->groups[g].vertex_user[v] < model->nvertices);
                    vp = model->vertices + v11m->groups[g].vertex_user[v];

                    if(flags & BR_MODU_VERTEX_POSITIONS) {
                        position->v[0] = vp->p.v[0] - model->pivot.v[0];
                        position->v[1] = vp->p.v[1] - model->pivot.v[1];
                        position->v[2] = vp->p.v[2] - model->pivot.v[2];
                    }

                    if(flags & BR_MODU_VERTEX_COLOURS) {
                        v11m->groups[g].vertex_colours[v] = BR_COLOUR_RGBA(vp->red, vp->grn, vp->blu, 255);
                        v11m->groups[g].vertex_index[v]   = vp->index;
                    }

                    if(flags & BR_MODU_VERTEX_MAPPING)
                        *map = vp->map;

                    if((flags & BR_MODU_VERTEX_NORMALS) && (model->flags & BR_MODF_CUSTOM_NORMALS)) {
                        normal->v[0] = BrFractionToScalar(vp->n.v[0]);
                        normal->v[1] = BrFractionToScalar(vp->n.v[1]);
                        normal->v[2] = BrFractionToScalar(vp->n.v[2]);
                    }
                }
            }
        }

        /*
         * Transcribe any face info
         */
        if(model->faces && (flags & MODU_FACE_COPY_FLAGS)) {

            for(g = 0; g < v11m->ngroups; g++) {
                for(f = 0; f < v11m->groups[g].nfaces; f++) {
                    eqn = v11m->groups[g].eqn + v;

                    ASSERT(v11m->groups[g].face_user[f] < model->nfaces);
                    fp = model->faces + v11m->groups[g].face_user[f];

                    if(flags & BR_MODU_FACE_COLOURS)
                        v11m->groups[g].face_colours[f] = BR_COLOUR_RGBA(fp->red, fp->grn, fp->blu, fp->index);

                    if((flags & BR_MODU_FACE_EQUATIONS) && (model->flags & BR_MODF_CUSTOM_EQUATIONS)) {
                        eqn->v[0] = BrFractionToScalar(fp->n.v[0]);
                        eqn->v[1] = BrFractionToScalar(fp->n.v[1]);
                        eqn->v[2] = BrFractionToScalar(fp->n.v[2]);
                        eqn->v[3] = fp->d;
                    }
                }
            }
        }

        if(flags & BR_MODU_VERTEX_POSITIONS) {
            if(!(model->flags & BR_MODF_CUSTOM_EQUATIONS))
                RegenerateFaceNormals(v11m);
        }

        /*
         * Opt-in, because this runs once per update and an update can arrive once a frame on a
         * streamed mesh; see MODU_VERTEX_TANGENT_FLAGS.
         */
        if(flags & MODU_VERTEX_TANGENT_FLAGS)
            PrepareTangents(model, v11m);

        v11m->bounds = model->bounds;
        v11m->radius = model->radius;
        if(centre_valid && centred_radius < model->radius) {
            v11m->centre         = centre;
            v11m->centred_radius = centred_radius;
        } else {
            v11m->centre.v[0]    = 0;
            v11m->centre.v[1]    = 0;
            v11m->centre.v[2]    = 0;
            v11m->centred_radius = model->radius;
        }
    } else {
        /*
         *	Regenerate from scratch...
         */

        /*
         * If model has no faces or vertices, do nothing
         */
        if(model->faces == NULL || model->vertices == NULL)
            return;

        /*
         * Generate all face normals
         */
        if(!(model->flags & BR_MODF_CUSTOM_EQUATIONS))
            PrepareFaceNormals(model);

        /*
         * Check that faces do not reference non-existant vertices and set
         * flag to say of model uses default material
         */
        fp = model->faces;
        model->flags &= ~MODF_USES_DEFAULT;

        for(f = 0; f < model->nfaces; f++, fp++) {

            if(fp->material == NULL)
                model->flags |= MODF_USES_DEFAULT;

            for(v = 0; v < 3; v++)
                if(fp->vertices[v] >= model->nvertices)
                    BR_ERROR2("face references invalid vertex f=%d v=%d", f, v);
        }

        PrepareGroups(model);
        PrepareTangents(model, model->prepared);
        BrPrepareEdges(model);

        v11m = model->prepared;

        v11m->bounds = model->bounds;
        v11m->radius = model->radius;
        if(centre_valid && centred_radius < model->radius) {
            v11m->centre         = centre;
            v11m->centred_radius = centred_radius;
        } else {
            v11m->centre.v[0]    = 0;
            v11m->centre.v[1]    = 0;
            v11m->centre.v[2]    = 0;
            v11m->centred_radius = model->radius;
        }
    }

    /*
     * Release original faces and vertices if model is not updateable
     */
    if(!(model->flags & BR_MODF_UPDATEABLE)) {
        if(model->faces)
            BrResFree(model->faces);

        if(model->vertices)
            BrResFree(model->vertices);

        model->faces    = NULL;
        model->vertices = NULL;

        model->nfaces    = 0;
        model->nvertices = 0;
    }

    /*
     * Generate stored object, if renderer is available
     */
    if(v1db.renderer != NULL && v1db.format_model != NULL) {
        (void)ObjectQuery(v1db.format_model, &stored_only, BRT_STORED_ONLY_B);

        if(stored_only || (!(model->flags & BR_MODF_UPDATEABLE) && (model->flags & BR_MODF_FACES_ONLY)))
            GenerateStoredModel(model);
    }
}

/*
 * Clear up a prepared model
 */
void BrModelClear(struct br_model *model)
{
    if(model->stored) {
        ObjectFree(model->stored);
        model->stored = NULL;
    }
}

void BrModelClearPrepared(struct br_model *model)
{
    if(model->prepared) {
        BrResFree(model->prepared);
        model->prepared = NULL;
    }
}
