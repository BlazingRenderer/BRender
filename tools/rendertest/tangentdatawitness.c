/*
 * The tangent-data witness.
 *
 * A tangent frame crosses two boundaries that nothing else in this tool looks at. The glTF
 * reader has to drop a TANGENT whose primitive supplies no NORMAL - the format says the tangents
 * are ignored there, because a tangent is a direction in the surface the normal defines - and it
 * has to keep one whose primitive does. The native chunk has to carry a frame on some vertices
 * and none on others, because a whole-or-nothing chunk costs a model every frame it has as soon
 * as one vertex lacks one.
 *
 * Both are about data surviving a boundary rather than about pixels, so this asserts on the
 * vertices that come back out. The files never reach the disk: BrMemFileInstall gives the file
 * layer one in-memory file, as the material witness does, and no device is involved.
 *
 * Nothing here has a stored expectation: the bytes and the values are in the cases.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include <brender.h>
#include <brddi.h>
#include "brmemfs.h"

#include "rt_demo.h"
#include "tangentdatawitness.h"

static int tdw_failures;

#define TDW_FAIL(...)                  \
    do {                               \
        BrLogError("RT", __VA_ARGS__); \
        tdw_failures++;                \
    } while(0)

/*
 * A triangle's worth of attributes in one buffer: three positions, three normals, three
 * tangents of four components, three uv pairs, as little-endian float32 in the order the
 * accessors below name. The two fixtures differ only in whether NORMAL is there, which is the
 * one thing the case is about.
 */
static const char tdw_gltf_tangent_only
    [] = "{\"asset\":{\"version\":\"2.0\"},\"scene\":0,\"scenes\":[{\"nodes\":[0]}],\"nodes\":[{\"mesh\":0}],"
         "\"meshes\":[{\"primitives\":[{\"attributes\":{\"POSITION\":0,\"TANGENT\":1,\"TEXCOORD_0\":2}}]}],"
         "\"buffers\":[{\"byteLength\":108,\"uri\":\"data:application/octet-stream;base64,"
         "AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAACAPwAAAAAAAAAA"
         "AACAPwAAgD8AAAAAAAAAAAAAgD8AAIA/AAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/"
         "AAAAAAAAAAAAAIA/\"}],"
         "\"bufferViews\":[{\"buffer\":0,\"byteLength\":108,\"target\":34962}],"
         "\"accessors\":["
         "{\"bufferView\":0,\"byteOffset\":0,\"componentType\":5126,\"count\":3,\"type\":\"VEC3\",\"min\":[0,0,0],\"max\":[1,1,0]},"
         "{\"bufferView\":0,\"byteOffset\":36,\"componentType\":5126,\"count\":3,\"type\":\"VEC4\"},"
         "{\"bufferView\":0,\"byteOffset\":84,\"componentType\":5126,\"count\":3,\"type\":\"VEC2\"}]}";

static const char tdw_gltf_tangent_and_normal
    [] = "{\"asset\":{\"version\":\"2.0\"},\"scene\":0,\"scenes\":[{\"nodes\":[0]}],\"nodes\":[{\"mesh\":0}],"
         "\"meshes\":[{\"primitives\":[{\"attributes\":{\"POSITION\":0,\"NORMAL\":1,\"TANGENT\":2,\"TEXCOORD_0\":3}}]}],"
         "\"buffers\":[{\"byteLength\":144,\"uri\":\"data:application/octet-stream;base64,"
         "AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"
         "AAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/AACAPwAAAAAAAAAAAACAPwAAgD8AAAAA"
         "AAAAAAAAgD8AAIA/AAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/\"}],"
         "\"bufferViews\":[{\"buffer\":0,\"byteLength\":144,\"target\":34962}],"
         "\"accessors\":["
         "{\"bufferView\":0,\"byteOffset\":0,\"componentType\":5126,\"count\":3,\"type\":\"VEC3\",\"min\":[0,0,0],\"max\":[1,1,0]},"
         "{\"bufferView\":0,\"byteOffset\":36,\"componentType\":5126,\"count\":3,\"type\":\"VEC3\"},"
         "{\"bufferView\":0,\"byteOffset\":72,\"componentType\":5126,\"count\":3,\"type\":\"VEC4\"},"
         "{\"bufferView\":0,\"byteOffset\":120,\"componentType\":5126,\"count\":3,\"type\":\"VEC2\"}]}";

/* Whether the vertex carries the (1, 0, 0) frame with w = +1 the fixture's accessor holds. */
static br_boolean tdw_is_fixture_frame(const br_vertex *v)
{
    return v->t.v[0] == BR_FRACTION(1.0) && v->t.v[1] == BR_FRACTION(0.0) && v->t.v[2] == BR_FRACTION(0.0) && v->t.v[3] == BR_FRACTION(1.0);
}

/* Whether the vertex carries no frame at all: w, and every component, zero. */
static br_boolean tdw_is_no_frame(const br_vertex *v)
{
    return v->t.v[0] == BR_FRACTION(0.0) && v->t.v[1] == BR_FRACTION(0.0) && v->t.v[2] == BR_FRACTION(0.0) && v->t.v[3] == BR_FRACTION(0.0);
}

static void tdw_frame_text(const br_vertex *v, char *out, size_t size)
{
    snprintf(out, size, "(%g, %g, %g) w %g", BrScalarToFloat(v->t.v[0]), BrScalarToFloat(v->t.v[1]), BrScalarToFloat(v->t.v[2]),
             BrScalarToFloat(v->t.v[3]));
}

/*
 * One glTF through the reader. `supplied` says what the file carried: a primitive with a NORMAL
 * and a TANGENT keeps the tangent and marks the model as supplying them; a primitive with a
 * TANGENT and no NORMAL has no surface for the tangent to be a direction in, so the reader
 * drops it and the model is left to generate its own.
 */
static void tdw_gltf_case(const char *name, const char *json, br_boolean supplied)
{
    memfile_store   store    = {.filename = "witness.gltf", .data = (br_uint_8 *)json, .size = BrStrLen(json)};
    br_filesystem  *previous = BrMemFileInstall(&store);
    br_fmt_results *results  = BrFmtGLTFActorLoadMany(store.filename, NULL);
    br_model       *model;
    const int       before = tdw_failures;
    char            text[96];

    BrMemFileRestore(previous);

    if(results == NULL) {
        TDW_FAIL("%s: the reader returned nothing.", name);
        return;
    }

    if(results->nmodels != 1 || results->models[0] == NULL || results->models[0]->nvertices != 3) {
        TDW_FAIL("%s: expected one model of three vertices.", name);
        goto out;
    }

    model = results->models[0];

    for(int i = 0; i < 3; ++i) {
        const br_vertex *v = model->vertices + i;

        if(supplied ? !tdw_is_fixture_frame(v) : !tdw_is_no_frame(v)) {
            tdw_frame_text(v, text, sizeof(text));
            TDW_FAIL("%s: vertex %d came back with %s, but the file's primitive %s.", name, i, text,
                     supplied ? "supplied (1, 0, 0) with w = +1" : "supplied no normal, so its tangent has to be dropped");
        }
    }

    if(supplied != ((model->flags & BR_MODF_CUSTOM_TANGENTS) != 0)) {
        TDW_FAIL("%s: BR_MODF_CUSTOM_TANGENTS is %s, and the primitive %s.", name,
                 (model->flags & BR_MODF_CUSTOM_TANGENTS) != 0 ? "set" : "clear", supplied ? "supplied a tangent" : "supplied none");
    }

    /* The same rule for the normal, which is what the tangent is a direction against. */
    if(supplied != ((model->flags & BR_MODF_CUSTOM_NORMALS) != 0))
        TDW_FAIL("%s: BR_MODF_CUSTOM_NORMALS is %s, and the primitive %s.", name,
                 (model->flags & BR_MODF_CUSTOM_NORMALS) != 0 ? "set" : "clear", supplied ? "supplied a normal" : "supplied none");

    if(tdw_failures == before)
        BrLogInfo("RT",
                  "tangent data witness: %-20s %d vertices, CUSTOM_TANGENTS %s, and every vertex's frame is what the file's primitive "
                  "allows.",
                  name, (int)model->nvertices, (model->flags & BR_MODF_CUSTOM_TANGENTS) != 0 ? "set" : "clear");

out:
    for(br_size_t i = 0; i < results->nactors; ++i)
        if(results->actors[i] != NULL)
            BrActorFree(results->actors[i]);
    for(br_size_t i = 0; i < results->nmodels; ++i)
        if(results->models[i] != NULL)
            BrModelFree(results->models[i]);
    for(br_size_t i = 0; i < results->nmaterials; ++i)
        if(results->materials[i] != NULL)
            BrMaterialFree(results->materials[i]);
    BrResFree(results);
}

/*
 * The native round trip with a frame on some vertices and none on the others. What is written
 * for the vertices with no frame is absent, which this format can say per vertex, so the frames
 * on the rest survive: a model is saved with every frame it had, not with all of them or none.
 */
static void tdw_native_round_trip(void)
{
    static const struct {
        float p[3];
        float t[4];
    } vertices[3] = {
        {{0.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f, 1.0f} },
        {{1.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f, 0.0f} },
        {{0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f, -1.0f}},
    };
    memfile_store  store = {0};
    br_filesystem *previous;
    br_model      *source, *loaded = NULL;
    const int      before = tdw_failures;
    char           text[96];
    int            i;

    if((source = BrModelAllocate("tdw-round-trip", 3, 1)) == NULL) {
        TDW_FAIL("native-round-trip: could not allocate the model.");
        return;
    }

    for(i = 0; i < 3; ++i) {
        br_vertex *v = source->vertices + i;

        BrVector3SetFloat(&v->p, vertices[i].p[0], vertices[i].p[1], vertices[i].p[2]);
        v->map.v[0] = BR_SCALAR(i == 0 ? 0.0 : (i == 1 ? 1.0 : 0.0));
        v->map.v[1] = BR_SCALAR(i == 2 ? 1.0 : 0.0);
        v->n.v[0]   = BrScalarToFraction(BR_SCALAR(0.0));
        v->n.v[1]   = BrScalarToFraction(BR_SCALAR(0.0));
        v->n.v[2]   = BrScalarToFraction(BR_SCALAR(1.0));
        for(int k = 0; k < 4; ++k)
            v->t.v[k] = BR_FRACTION(vertices[i].t[k]);
    }

    source->faces[0].vertices[0] = 0;
    source->faces[0].vertices[1] = 1;
    source->faces[0].vertices[2] = 2;

    /* The frames are supplied, so the writer is told the model holds them. */
    source->flags |= BR_MODF_CUSTOM_NORMALS | BR_MODF_CUSTOM_TANGENTS | BR_MODF_UPDATEABLE;

    previous     = BrMemFileInstall(&store);
    br_uint_32 n = BrModelSave("witness.bmd", source);
    BrMemFileRestore(previous);

    if(n != 1 || store.data == NULL || store.size == 0) {
        TDW_FAIL("native-round-trip: could not save the model to the memory filesystem.");
        BrModelFree(source);
        return;
    }

    previous = BrMemFileInstall(&store);
    loaded   = BrModelLoad("witness.bmd");
    BrMemFileRestore(previous);

    if(loaded == NULL) {
        TDW_FAIL("native-round-trip: could not load the model back.");
        BrModelFree(source);
        return;
    }

    if(loaded->nvertices != 3)
        TDW_FAIL("native-round-trip: the model came back with %d vertices, not 3.", (int)loaded->nvertices);
    else {
        if(!((loaded->flags & BR_MODF_CUSTOM_TANGENTS) != 0))
            TDW_FAIL("native-round-trip: the loaded model does not say its tangents are supplied.");

        for(i = 0; i < 3; ++i) {
            const br_vertex *v  = loaded->vertices + i;
            br_boolean       ok = BR_TRUE;

            /* The chunk holds the fractions themselves, so a frame that survived is exact. */
            for(int k = 0; k < 4; ++k)
                if(v->t.v[k] != BR_FRACTION(vertices[i].t[k]))
                    ok = BR_FALSE;

            if(!ok) {
                tdw_frame_text(v, text, sizeof(text));
                TDW_FAIL("native-round-trip: vertex %d came back with %s, and it was saved with (%g, %g, %g) w %g.", i, text,
                         vertices[i].t[0], vertices[i].t[1], vertices[i].t[2], vertices[i].t[3]);
            }
        }

        if(tdw_failures == before)
            BrLogInfo("RT",
                      "tangent data witness: native-round-trip kept the frames on the two vertices that had one and wrote no frame for "
                      "the third.");
    }

    BrModelFree(loaded);
    BrModelFree(source);
}

br_error rt_tangent_data_witness_run(rt_demo *demo)
{
    (void)demo;
    tdw_failures = 0;

    tdw_gltf_case("tangent-without-normal", tdw_gltf_tangent_only, BR_FALSE);
    tdw_gltf_case("tangent-and-normal", tdw_gltf_tangent_and_normal, BR_TRUE);
    tdw_native_round_trip();

    if(tdw_failures == 0)
        BrLogInfo("RT", "tangent data witness passed (glTF's TANGENT rule and the native chunk's per-vertex frames).");

    return tdw_failures == 0 ? BRE_OK : BRE_FAIL;
}
