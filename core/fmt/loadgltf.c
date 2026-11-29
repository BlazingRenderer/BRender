#include <limits.h>

#include <stdbool.h>
#include <brender.h>

#include "brassert.h"

#include "cbase64.h"
#include "brstb.h"
#include "cgltf.h"

#include "brmemfs.h"

/* Defined in animgltf.c */
br_animation_set      *BrFmtGLTFAnimBuildSet(const cgltf_data *data, br_uint_32 nnodes, void *res_parent);
br_animation_instance *BrFmtGLTFAnimBuildInstance(br_animation_set *set, br_actor **all_actors, br_uint_32 nnodes, void *res_parent);

/*
 * Default GLTF conversion options
 */
static br_gltf_options _BrDefaultGLTFOptions = {
    .base_path = NULL,
    .pm_type   = BR_PMT_RGBA_8888,
};

typedef struct br_gltf_load_state {
    cgltf_data            *data;
    br_fmt_results        *results;
    const br_gltf_options *options;
    const char            *base_path; /**< Directory for resolving relative URIs (with trailing slash). */

    br_actor **all_actors; /**< All actors in the same order as the file. */
} br_gltf_load_state;

static void *cgltf_alloc_br(void *user, cgltf_size size)
{
    return BrResAllocate(user, size, BR_MEMORY_SCRATCH);
}

static void cgltf_free_br(void *user, void *ptr)
{
    if(ptr == NULL)
        return;

    (void)user;
    BrResFree(ptr);
}

static cgltf_result cgltf_load_brfile(const cgltf_memory_options *memory_options, const cgltf_file_options *file_options, const char *path,
                                      cgltf_size *size, void **data)
{
    cgltf_size declared = *size;

    (void)file_options;

    if((*data = BrFileLoad(memory_options->user_data, path, size)) == NULL) {
        return cgltf_result_io_error;
    }

    if(declared != 0 && *size < declared) {
        BrLogError("GLTF",
                   "buffer file \"%s\" is %lu bytes where the file declares %lu; every buffer view inside the declared range would be "
                   "read past the end of the data that was loaded",
                   path, (unsigned long)*size, (unsigned long)declared);
        return cgltf_result_data_too_short;
    }

    return cgltf_result_success;
}

static void cgltf_release_brfile(const cgltf_memory_options *memory_options, const cgltf_file_options *file_options, void *data)
{
    (void)memory_options;
    (void)file_options;

    if(data == NULL)
        return;

    BrResFree(data);
}

typedef struct br_gltf_load_prim_info {
    const cgltf_attribute *attrib_position;
    const cgltf_attribute *attrib_normal;
    const cgltf_attribute *attrib_colour;
    const cgltf_attribute *attrib_texcoord;
    const cgltf_attribute *attrib_tangent;
    br_size_t              input_index_count;
    br_size_t              input_vertex_count;
    br_size_t              output_vertex_count;
    br_size_t              output_face_count;
    const cgltf_accessor  *indices;
} br_gltf_load_prim_info;

/*
 * Is this URI a base64 data URI - the one form whose payload this loader
 * decodes in place? A URI without the ;base64 marker before the comma is read
 * as a path, even when it starts with "data:". load_pixelmap() has to tell a
 * data URI whose payload failed to decode from a URI that was never one, so
 * the rule is stated once, here.
 */
static br_boolean is_base64_data_uri(const char *uri)
{
    const char *comma;

    if(BrStrNCmp(uri, "data:", 5) != 0)
        return BR_FALSE;

    comma = BrStrChr(uri, ',');
    if(comma == NULL || comma - uri < 7)
        return BR_FALSE;

    return BrStrNCmp(comma - 7, ";base64", 7) == 0;
}

void *unbuild_data_url(void *res, const char *uri, size_t *size)
{
    const char         *comma;
    size_t              in_len, out_len;
    void               *data_out;
    cbase64_decodestate ds;

    if(!is_base64_data_uri(uri))
        return NULL;

    comma = BrStrChr(uri, ',');

    in_len = BrStrLen(comma + 1);
    if((out_len = cbase64_calc_decoded_length(comma + 1, in_len)) == 0)
        return NULL;

    data_out = BrResAllocate(res, out_len, BR_MEMORY_APPLICATION);

    cbase64_init_decodestate(&ds);
    out_len = cbase64_decode_block(comma + 1, in_len, data_out, &ds);

    *size = out_len;
    return data_out;
}

/*
 * Refuse the file for an image whose payload is present but could not be
 * turned into a pixelmap. A missing image leaves a NULL entry and the scene
 * loads without it; an image that is there and broken is a defect in the asset
 * rather than a fact about the environment, so the load is refused instead.
 * The image is named by index and URI, as the check_*() helpers name a mesh, a
 * primitive and a value.
 */
static br_error image_not_decodable(br_size_t image_index, const cgltf_image *image)
{
    BrLogError("GLTF", "image %lu (\"%s\") is present but could not be decoded; refusing to load rather than rendering the scene without it",
               (unsigned long)image_index, image->uri != NULL ? image->uri : (image->name != NULL ? image->name : "<unnamed>"));
    return BRE_FAIL;
}

/*
 * Does this map's sample allocation actually hold the rows its header claims?
 * The .pix reader allocates whatever the PIXELS chunk holds and takes the rest of
 * the geometry from the header, so a chunk of zero length, or one shorter than
 * width x height, leaves a map with a width, a height and a stride but too little
 * behind them. BrResSize() is the allocation, so it is the quantity to compare.
 * A map's stride cannot be the thing that is wrong: the reader recomputes
 * row_bytes from the width, so a payload cannot deliver a mis-strided one.
 */
static br_boolean map_whole(const br_pixelmap *pm)
{
    if(pm->pixels == NULL || pm->width <= 0 || pm->height <= 0 || pm->row_bytes <= 0)
        return BR_FALSE;

    if(BrResSize(pm->pixels) < (br_size_t)pm->row_bytes * (br_size_t)pm->height)
        return BR_FALSE;

    return pm->map == NULL || map_whole(pm->map);
}

/*
 * The map as it was saved, deliberately not converted to the output type the way
 * an ordinary image is: preserving it is the only reason the payload exists.
 */
static br_error load_pix_payload(br_gltf_load_state *state, br_size_t image_index, const cgltf_image *image, br_pixelmap **out)
{
    memfile_store  store = {0};
    br_filesystem *previous;
    br_pixelmap   *loaded[1] = {0};
    br_uint_32     n;
    void          *raw;
    size_t         size;

    if((raw = unbuild_data_url(state, image->uri, &size)) == NULL)
        return image_not_decodable(image_index, image);

    store.data = raw;
    store.size = size;

    previous = BrMemFileInstall(&store);
    n        = BrPixelmapLoadMany("memory.pix", loaded, 1);
    BrMemFileRestore(previous);

    BrResFree(raw);

    /*
     * A map whose sample buffer is NULL is a broken stream, not a map: the
     * identifier and the pixel chunk are what a truncated or desynchronised
     * payload loses first, and handing the material a map with a width and a
     * height but no pixels defers the failure to the rasteriser.
     */
    if(n != 1 || loaded[0] == NULL || !map_whole(loaded[0])) {
        if(loaded[0] != NULL)
            BrPixelmapFree(loaded[0]);

        return image_not_decodable(image_index, image);
    }

    /*
     * BrPixelmapLoadMany() hands back a root; anchor it to the load like the clone below, so
     * a failure later takes it with everything else.
     */
    BrResAdd(state, loaded[0]);

    *out = loaded[0];

    return BRE_OK;
}

/*
 * Turn one glTF image into a pixelmap.
 *
 * Returns BRE_OK and leaves *out NULL for an image the loader could not obtain
 * - a URI naming a file that is not there, or one it cannot read. Absence is a
 * deployment state rather than a defect in the file, and an image is optional -
 * unlike a buffer, which carries the geometry - so it is left unconverted.
 * Returns BRE_FAIL for an image that *is* there and could not be decoded - a
 * malformed data URI, a zero-byte or truncated file, a buffer view with no data
 * - because that is a bug in the asset and rendering without it hides the one
 * failure that matters.
 */
static br_error load_pixelmap(br_gltf_load_state *state, br_size_t image_index, const cgltf_image *image, br_pixelmap **out)
{
    void        *raw_data, *pixels;
    br_pixelmap *pixelmap, *tmp;
    size_t       size;
    int          x, y;
    int          owns_raw = 0;

    *out = NULL;

    /*
     * GLB: images stored in buffer views.
     */
    if(image->buffer_view != NULL) {
        raw_data = (void *)cgltf_buffer_view_data(image->buffer_view);
        size     = image->buffer_view->size;

        if(raw_data == NULL)
            return image_not_decodable(image_index, image);
    } else if(image->uri != NULL) {
        if(BrStrNCmp(image->uri, CGLTF_BR_PIX_URI, BR_ASIZE(CGLTF_BR_PIX_URI) - 1) == 0)
            return load_pix_payload(state, image_index, image, out);

        if(is_base64_data_uri(image->uri)) {
            /*
             * The payload is in the file, so a data URI that does not decode
             * is malformed rather than missing.
             */
            if((raw_data = unbuild_data_url(state, image->uri, &size)) == NULL)
                return image_not_decodable(image_index, image);

            owns_raw = 1;
        } else {
            char      *path = BrResSprintf(state, "%s%s", state->base_path, image->uri);
            cgltf_size fsize;

            raw_data = BrFileLoad(state, path, &fsize);

            if(raw_data == NULL) {
                /*
                 * BrFileLoad returns NULL both for a file that is not there and
                 * for one that is there but empty. Probe it: a file that opens
                 * was obtained and is therefore broken, while one that does not
                 * is absent - as is one that exists but cannot be opened, such
                 * as a file with no read permission or a broken symlink, which
                 * the loader never obtained at all.
                 */
                void *handle = BrFileOpenRead(path, 0, NULL, NULL);

                BrResFree(path);

                if(handle == NULL) {
                    BrLogInfo("GLTF", "image %lu (\"%s\") could not be read; leaving it unconverted", (unsigned long)image_index, image->uri);
                    return BRE_OK;
                }

                BrFileClose(handle);
                return image_not_decodable(image_index, image);
            }

            BrResFree(path);
            size     = (size_t)fsize;
            owns_raw = 1;
        }
    } else {
        /*
         * glTF requires an image to carry its payload in a URI or a buffer
         * view; with neither there is nothing to obtain, so it is absent rather
         * than broken.
         */
        BrLogInfo("GLTF", "image %lu has neither a URI nor a buffer view; leaving it unconverted", (unsigned long)image_index);
        return BRE_OK;
    }

    if(size > INT_MAX) {
        if(owns_raw)
            BrResFree(raw_data);
        return image_not_decodable(image_index, image);
    }

    if((pixels = stbi_load_from_memory(raw_data, (int)size, &x, &y, NULL, 4)) == NULL) {
        if(owns_raw)
            BrResFree(raw_data);
        return image_not_decodable(image_index, image);
    }

    if(owns_raw)
        BrResFree(raw_data);

    if((tmp = BrPixelmapAllocate(BR_PMT_RGBA_8888_ARR, x, y, pixels, BR_PMAF_NORMAL)) == NULL) {
        BrMemFree(pixels);
        BrLogError("GLTF", "Pixelmap allocation failed for image %lu (\"%s\").", (unsigned long)image_index,
                   image->uri != NULL ? image->uri : (image->name != NULL ? image->name : "<unnamed>"));
        return BRE_FAIL;
    }

    tmp->identifier = (char *)image->name; /* NB: This is safe, the clone below will copy it. */

    pixelmap = BrPixelmapCloneTyped(tmp, state->options->pm_type);

    BrPixelmapFree(tmp);
    BrMemFree(pixels);

    /*
     * The clone is a root resource; anchor it to the load so that a failure later in the
     * load takes it away with everything else. BrFmtGLTFActorLoadMany() moves it to the
     * result once the load has succeeded.
     */
    if(pixelmap != NULL)
        BrResAdd(state, pixelmap);

    *out = pixelmap;
    return BRE_OK;
}

static const cgltf_texture_view *base_color_texture(const cgltf_material *material)
{
    const cgltf_texture_view *base = &material->pbr_metallic_roughness.base_color_texture;
    return material->has_pbr_metallic_roughness && base->texture != NULL ? base : NULL;
}

static cgltf_int texture_texcoord(const cgltf_texture_view *view)
{
    return view->has_transform && view->transform.has_texcoord ? view->transform.texcoord : view->texcoord;
}

static cgltf_int primitive_texcoord(const cgltf_primitive *prim, const cgltf_data *data)
{
    if(data->brender_materials_count != 0 || prim->material == NULL)
        return -1;

    const cgltf_texture_view *base = base_color_texture(prim->material);
    if(base != NULL)
        return texture_texcoord(base);

    const cgltf_texture_view *normal = &prim->material->normal_texture;
    return normal->texture != NULL ? texture_texcoord(normal) : -1;
}

/*
 * Picks the attributes this loader takes from one primitive, and reports through tangent_ignored
 * whether it dropped a tangent because the primitive supplied no normal.
 */
static br_gltf_load_prim_info *filter_primitive_attributes(br_gltf_load_prim_info *info, const cgltf_primitive *prim, cgltf_int texcoord,
                                                           br_boolean *tangent_ignored)
{
    const cgltf_attribute *attrib_position = NULL;
    const cgltf_attribute *attrib_normal   = NULL;
    const cgltf_attribute *attrib_colour   = NULL;
    const cgltf_attribute *attrib_texcoord = NULL;
    const cgltf_attribute *attrib_tangent  = NULL;
    int                    index_position  = INT_MAX;
    int                    index_normal    = INT_MAX;
    int                    index_colour    = INT_MAX;
    int                    index_texcoord  = INT_MAX;
    int                    index_tangent   = INT_MAX;
    br_size_t              index_count;
    br_size_t              output_vertex_count;
    br_size_t              output_face_count;

    for(br_size_t i = 0; i < prim->attributes_count; ++i) {
        const cgltf_attribute *attrib = prim->attributes + i;

        switch(prim->attributes[i].type) {
            case cgltf_attribute_type_position:
                if(attrib->index < index_position) {
                    attrib_position = attrib;
                    index_position  = attrib->index;
                }
                break;

            case cgltf_attribute_type_normal:
                if(attrib->index < index_normal) {
                    attrib_normal = attrib;
                    index_normal  = attrib->index;
                }
                break;

            case cgltf_attribute_type_color:
                if(attrib->index < index_colour) {
                    attrib_colour = attrib;
                    index_colour  = attrib->index;
                }
                break;

            case cgltf_attribute_type_texcoord:
                if(attrib->index == texcoord || (index_texcoord != texcoord && attrib->index < index_texcoord)) {
                    attrib_texcoord = attrib;
                    index_texcoord  = attrib->index;
                }
                break;

            case cgltf_attribute_type_tangent:
                if(attrib->index < index_tangent) {
                    attrib_tangent = attrib;
                    index_tangent  = attrib->index;
                }
                break;

            default:
                continue;
        }
    }

    /*
     * "When normals are not specified, the mesh primitive has implicit flat normals. The provided
     * tangents are ignored in this case": a tangent frame is built against the normal, so a
     * tangent whose primitive supplied none has nothing to be built against and is dropped here.
     * Checked after the loop because NORMAL may follow TANGENT.
     */
    *tangent_ignored = BR_FALSE;
    if(attrib_normal == NULL && attrib_tangent != NULL) {
        attrib_tangent   = NULL;
        *tangent_ignored = BR_TRUE;
    }

    /*
     * The count the model is sized from: the primitive's index count, or the
     * vertex count of its first attribute when it is not indexed.
     * check_primitive_attributes(), check_primitive_attribute_counts() and
     * check_primitive_counts() refuse a primitive whose attributes are absent
     * or disagree on their count, and one whose count does not fit its mode.
     */
    index_count = prim->indices ? prim->indices->count : prim->attributes[0].data->count;

    switch(prim->type) {
        case cgltf_primitive_type_triangles: {
            ASSERT(index_count % 3 == 0 && index_count > 0);

            output_vertex_count = prim->attributes[0].data->count;
            output_face_count   = index_count / 3;
            break;
        }

        case cgltf_primitive_type_triangle_strip:
        case cgltf_primitive_type_triangle_fan:
            ASSERT(index_count >= 3);
            output_vertex_count = prim->attributes[0].data->count;
            output_face_count   = index_count - 2;
            break;

        default:
            /*
             * Unreachable: check_primitive_modes() rejects a file carrying any
             * other mode before a model is built.
             */
            ASSERT(BR_FALSE);
            output_vertex_count = 0;
            output_face_count   = 0;
            break;
    }

    *info = (br_gltf_load_prim_info){
        .attrib_position     = attrib_position,
        .attrib_normal       = attrib_normal,
        .attrib_colour       = attrib_colour,
        .attrib_texcoord     = attrib_texcoord,
        .attrib_tangent      = attrib_tangent,
        .input_index_count   = index_count,
        .input_vertex_count  = prim->attributes[0].data->count,
        .output_vertex_count = output_vertex_count,
        .output_face_count   = output_face_count,
        .indices             = prim->indices,
    };
    return info;
}

static void check_primitive_bump_uv(const cgltf_primitive *prim, const cgltf_attribute *uv, const br_gltf_load_state *state)
{
    if(state->data->brender_materials_count != 0 || prim->material == NULL)
        return;

    br_material *mat = state->results->materials[cgltf_material_index(state->data, prim->material)];
    if(mat->bump_map == NULL)
        return;

    cgltf_int texcoord = texture_texcoord(&prim->material->normal_texture);
    if(uv == NULL || uv->index != texcoord) {
        BrLogWarn("GLTF", "material \"%s\": ignoring normalTexture because a primitive lacks TEXCOORD_%d",
                  mat->identifier != NULL ? mat->identifier : "<unnamed>", texcoord);
        /* One material is shared by all primitives that reference it. */
        mat->bump_map = NULL;
    }
}

static br_model *create_model(const cgltf_mesh *mesh, br_gltf_load_state *state)
{
    br_model               *model;
    br_gltf_load_prim_info *primitive_info;
    br_size_t               num_faces        = 0;
    br_size_t               num_vertices     = 0;
    br_boolean              tangents_ignored = BR_FALSE;

    primitive_info = BrResAllocate(state, mesh->primitives_count * sizeof(br_gltf_load_prim_info), BR_MEMORY_SCRATCH);

    /*
     * Precalculate everything to get sizing.
     */
    for(br_size_t i = 0; i < mesh->primitives_count; ++i) {
        br_boolean                    tangent_ignored;
        const cgltf_primitive        *prim = mesh->primitives + i;
        const br_gltf_load_prim_info *info = filter_primitive_attributes(primitive_info + i, prim, primitive_texcoord(prim, state->data),
                                                                         &tangent_ignored);
        check_primitive_bump_uv(prim, info->attrib_texcoord, state);
        tangents_ignored |= tangent_ignored;
        num_vertices += info->output_vertex_count;
        num_faces += info->output_face_count;
    }

    /* Once for the model, however many of its primitives supplied the pair. */
    if(tangents_ignored)
        BrLogWarn("GLTF", "mesh \"%s\": ignoring TANGENT because a primitive has no NORMAL", mesh->name != NULL ? mesh->name : "<unnamed>");

    if(num_vertices > INT_MAX || num_faces > INT_MAX) {
        BrResFree(primitive_info);
        return NULL;
    }

    if(num_vertices == 0 || num_faces == 0) {
        BrResFree(primitive_info);
        return NULL;
    }

    /*
     * Allocate and fill the model.
     */
    model = BrModelAllocate(mesh->name, (int)num_vertices, (int)num_faces);

    br_vertex *vp = model->vertices;
    br_face   *fp = model->faces;

    br_size_t vertex_base = 0;
    for(br_size_t i = 0; i < mesh->primitives_count; ++i) {
        const cgltf_primitive        *prim = mesh->primitives + i;
        const br_gltf_load_prim_info *info = primitive_info + i;

        /*
         * Catch cases of unsupported types (i.e. anything that's not a triangle).
         */
        if(info->output_vertex_count == 0 || info->output_face_count == 0) {
            continue;
        }

        /*
         * Set face materials if we have them.
         */
        if(prim->brender_material != NULL) {
            br_face *base_face = fp;
            for(br_size_t f = 0; f < info->output_face_count; ++f) {
                base_face[f].material = state->results->materials[prim->brender_material - state->data->brender_materials];
            }
        } else if(prim->material != NULL) {
            br_face *base_face = fp;
            for(br_size_t f = 0; f < info->output_face_count; ++f) {
                base_face[f].material = state->results->materials[cgltf_material_index(state->data, prim->material)];
            }
        }

        /*
         * Copy over the vertex data. This is the same regardless of type.
         */
        ASSERT(info->input_vertex_count == info->output_vertex_count);
        for(br_size_t v = 0; v < info->output_vertex_count; ++v, ++vp) {
            if(info->attrib_position != NULL) {
                cgltf_accessor_read_float(info->attrib_position->data, v, vp->p.v, 3);
            }

            if(info->attrib_normal != NULL) {
                cgltf_accessor_read_float(info->attrib_normal->data, v, vp->n.v, 3);
            }

            if(info->attrib_colour != NULL) {
                br_vector3 vv;
                cgltf_accessor_read_float(info->attrib_colour->data, v, vv.v, 3);
                BrVector3Clamp(&vv, &vv, 0.0f, 1.0f);

                vp->red = (br_uint_8)(vv.v[0] * 255.0f);
                vp->grn = (br_uint_8)(vv.v[1] * 255.0f);
                vp->blu = (br_uint_8)(vv.v[2] * 255.0f);
            }

            if(info->attrib_texcoord != NULL) {
                cgltf_accessor_read_float(info->attrib_texcoord->data, v, vp->map.v, 2);
            }

            if(info->attrib_tangent != NULL) {
                cgltf_float t[4] = {0.0f, 0.0f, 0.0f, 0.0f};

                /* A VEC3 accessor, which glTF does not allow here, has no w and leaves t[3] at zero. */
                cgltf_accessor_read_float(info->attrib_tangent->data, v, t, BR_ASIZE(t));

                vp->t.v[0] = BrFloatToScalar(t[0]);
                vp->t.v[1] = BrFloatToScalar(t[1]);
                vp->t.v[2] = BrFloatToScalar(t[2]);

                /*
                 * w is the bitangent's sign and never a weight, so it is snapped here: -1 at or
                 * below -1, +1 at or above +1, and no usable tangent for anything else - a value
                 * in between, a NaN (which fails both comparisons) or a missing w.
                 */
                vp->t.v[3] = BrScalarToFraction(t[3] <= -1.0f ? -1.0f : (t[3] >= 1.0f ? 1.0f : 0.0f));
            }
        }

        switch(prim->type) {

            case cgltf_primitive_type_triangles:

                if(info->indices != NULL) {
                    for(br_size_t v = 0; v < info->input_index_count; v += 3, ++fp) {
                        fp->vertices[0] = vertex_base + cgltf_accessor_read_index(info->indices, v + 0);
                        fp->vertices[1] = vertex_base + cgltf_accessor_read_index(info->indices, v + 1);
                        fp->vertices[2] = vertex_base + cgltf_accessor_read_index(info->indices, v + 2);
                    }
                } else {
                    for(br_size_t v = 0; v < info->input_index_count; v += 3, ++fp) {
                        fp->vertices[0] = vertex_base + v + 0;
                        fp->vertices[1] = vertex_base + v + 1;
                        fp->vertices[2] = vertex_base + v + 2;
                    }
                }
                break;

            case cgltf_primitive_type_triangle_strip:

                if(info->indices != NULL) {
                    for(br_uint_32 v = 0; v < info->input_index_count - 2; ++v, ++fp) {
                        if(v & 1u) {
                            fp->vertices[0] = vertex_base + cgltf_accessor_read_index(info->indices, v + 0);
                            fp->vertices[1] = vertex_base + cgltf_accessor_read_index(info->indices, v + 2);
                            fp->vertices[2] = vertex_base + cgltf_accessor_read_index(info->indices, v + 1);
                        } else {
                            fp->vertices[0] = vertex_base + cgltf_accessor_read_index(info->indices, v + 0);
                            fp->vertices[1] = vertex_base + cgltf_accessor_read_index(info->indices, v + 1);
                            fp->vertices[2] = vertex_base + cgltf_accessor_read_index(info->indices, v + 2);
                        }
                    }
                } else {
                    for(br_uint_32 v = 0; v < info->input_index_count - 2; ++v, ++fp) {
                        if(v & 1u) {
                            fp->vertices[0] = vertex_base + v + 0;
                            fp->vertices[1] = vertex_base + v + 2;
                            fp->vertices[2] = vertex_base + v + 1;
                        } else {
                            fp->vertices[0] = vertex_base + v + 0;
                            fp->vertices[1] = vertex_base + v + 1;
                            fp->vertices[2] = vertex_base + v + 2;
                        }
                    }
                }
                break;

            case cgltf_primitive_type_triangle_fan:

                if(info->indices != NULL) {
                    br_size_t center = vertex_base + cgltf_accessor_read_index(info->indices, 0);
                    for(br_uint_32 v = 1; v < info->input_index_count - 1; ++v, ++fp) {
                        fp->vertices[0] = center;
                        fp->vertices[1] = vertex_base + cgltf_accessor_read_index(info->indices, v + 0);
                        fp->vertices[2] = vertex_base + cgltf_accessor_read_index(info->indices, v + 1);
                    }
                } else {
                    for(br_uint_32 v = 1; v < info->input_index_count - 1; ++v, ++fp) {
                        fp->vertices[0] = vertex_base;
                        fp->vertices[1] = vertex_base + v + 0;
                        fp->vertices[2] = vertex_base + v + 1;
                    }
                }

                break;

            default:
                /*
                 * We don't support anything else.
                 */
                continue;
        }

        vertex_base += info->output_vertex_count;
    }

    /*
     * If any primitive had normals, tell BRender to use them
     * instead of regenerating from smoothing groups. Tangents are the same: the flag marks the
     * data as supplied, and a primitive that carried none has them generated for it. Only a
     * tangent that was taken counts, so a model whose every tangent was dropped for want of a
     * normal keeps the flag clear and has its tangents generated.
     */
    for(br_size_t i = 0; i < mesh->primitives_count; ++i) {
        if(primitive_info[i].attrib_normal != NULL)
            model->flags |= BR_MODF_CUSTOM_NORMALS;

        if(primitive_info[i].attrib_tangent != NULL)
            model->flags |= BR_MODF_CUSTOM_TANGENTS;
    }

    return model;
}

static float linear_to_srgb(float f)
{
    return (f <= 0.0031308f) ? f * 12.92f : 1.055f * powf(f, 1.0f / 2.4f) - 0.055f;
}

static void fill_texture_transform(br_matrix23 *mat, const cgltf_texture_view *view)
{
    if(!view->has_transform) {
        BrMatrix23Identity(mat);
        return;
    }

    const cgltf_texture_transform *xform = &view->transform;
    BrMatrix23Scale(mat, BrFloatToScalar(xform->scale[0]), BrFloatToScalar(xform->scale[1]));
    /* glTF UVs are Y-down; the KHR_texture_transform overview's GLSL example uses a Y-up rotation. */
    BrMatrix23PostRotate(mat, -BrRadianToAngle(xform->rotation));
    BrMatrix23PostTranslate(mat, BrFloatToScalar(xform->offset[0]), BrFloatToScalar(xform->offset[1]));
}

static void fill_normal_texture(br_material *mat, const cgltf_material *material, const cgltf_data *data, br_pixelmap **pixelmaps)
{
    if(material == NULL || material->normal_texture.texture == NULL)
        return;

    if(material->normal_texture.texture->image != NULL) {
        cgltf_size image_index = cgltf_image_index(data, material->normal_texture.texture->image);

        if(image_index < data->images_count && pixelmaps[image_index] != NULL) {
            mat->bump_map   = pixelmaps[image_index];
            mat->bump_scale = BrFloatToScalar(material->normal_texture.scale);
        }
    }
}

static void fill_normal_transform(br_material *mat, const cgltf_texture_view *normal, const cgltf_texture_view *base)
{
    const char *name = mat->identifier != NULL ? mat->identifier : "<unnamed>";
    br_matrix23 normal_transform, inverse;

    if(base != NULL && texture_texcoord(normal) != texture_texcoord(base)) {
        BrLogWarn("GLTF", "material \"%s\": ignoring normalTexture on TEXCOORD_%d; baseColorTexture uses TEXCOORD_%d", name,
                  texture_texcoord(normal), texture_texcoord(base));
        mat->bump_map = NULL;
        return;
    }

    fill_texture_transform(&normal_transform, normal);
    if(base == NULL || !base->has_transform) {
        mat->bump_map_transform = normal_transform;
        return;
    }

    if(BrMatrix23Inverse(&inverse, &mat->map_transform) == 0) {
        BrLogWarn("GLTF", "material \"%s\": ignoring normalTexture because the baseColorTexture transform cannot be inverted", name);
        mat->bump_map = NULL;
        return;
    }

    /* BRender applies bump_map_transform before map_transform; glTF transforms each texture independently. */
    BrMatrix23Mul(&mat->bump_map_transform, &normal_transform, &inverse);
}

static void fill_material(br_material *mat, const cgltf_material *material, const cgltf_data *data, br_pixelmap **pixelmaps)
{
    const cgltf_texture_view *base = base_color_texture(material);

    if(material->name != NULL) {
        mat->identifier = BrResStrDup(mat, material->name);
    }

    mat->flags |= BR_MATF_LIGHT;
    mat->mode &= ~BR_MATM_SHADING_MODE_MASK;
    mat->mode |= BR_MATM_SHADING_MODE_PHONG;

    if(material->double_sided)
        mat->flags |= BR_MATF_TWO_SIDED;

    fill_normal_texture(mat, material, data, pixelmaps);

    if(material->has_pbr_metallic_roughness) {
        const cgltf_pbr_metallic_roughness *pbr = &material->pbr_metallic_roughness;

        /*
         * Base colour factor -> sRGB vertex colour.
         */
        mat->colour = BR_COLOUR_RGBA((uint8_t)(linear_to_srgb(pbr->base_color_factor[0]) * 255.0f + 0.5f),
                                     (uint8_t)(linear_to_srgb(pbr->base_color_factor[1]) * 255.0f + 0.5f),
                                     (uint8_t)(linear_to_srgb(pbr->base_color_factor[2]) * 255.0f + 0.5f),
                                     (uint8_t)(pbr->base_color_factor[3] * 255.0f + 0.5f));

        mat->opacity = (br_uint_8)(pbr->base_color_factor[3] * 255.0f + 0.5f);

        /*
         * Base colour texture -> colour_map.
         */
        if(base != NULL) {
            const cgltf_texture *texture = base->texture;

            if(texture->image != NULL) {
                cgltf_size image_index = cgltf_image_index(data, texture->image);

                if(image_index < data->images_count && pixelmaps[image_index] != NULL) {
                    mat->colour_map = pixelmaps[image_index];
                }
            }

            if(texture->sampler != NULL) {
                const cgltf_sampler *sampler = texture->sampler;

                switch(sampler->wrap_s) {
                    case cgltf_wrap_mode_repeat:
                        mat->mode = (mat->mode & ~BR_MATM_MAP_WIDTH_LIMIT_MASK) | BR_MATM_MAP_WIDTH_LIMIT_WRAP;
                        break;
                    case cgltf_wrap_mode_clamp_to_edge:
                        mat->mode = (mat->mode & ~BR_MATM_MAP_WIDTH_LIMIT_MASK) | BR_MATM_MAP_WIDTH_LIMIT_CLAMP;
                        break;
                    case cgltf_wrap_mode_mirrored_repeat:
                        mat->mode = (mat->mode & ~BR_MATM_MAP_WIDTH_LIMIT_MASK) | BR_MATM_MAP_WIDTH_LIMIT_MIRROR;
                        break;
                    default:
                        break;
                }

                switch(sampler->wrap_t) {
                    case cgltf_wrap_mode_repeat:
                        mat->mode = (mat->mode & ~BR_MATM_MAP_HEIGHT_LIMIT_MASK) | BR_MATM_MAP_HEIGHT_LIMIT_WRAP;
                        break;
                    case cgltf_wrap_mode_clamp_to_edge:
                        mat->mode = (mat->mode & ~BR_MATM_MAP_HEIGHT_LIMIT_MASK) | BR_MATM_MAP_HEIGHT_LIMIT_CLAMP;
                        break;
                    case cgltf_wrap_mode_mirrored_repeat:
                        mat->mode = (mat->mode & ~BR_MATM_MAP_HEIGHT_LIMIT_MASK) | BR_MATM_MAP_HEIGHT_LIMIT_MIRROR;
                        break;
                    default:
                        break;
                }
            }

            fill_texture_transform(&mat->map_transform, base);
        }

        /*
         * Roughness -> Blinn-Phong power inversion:
         *   roughness = pow(2 / (power + 2), 0.25)
         *   roughness^4 = 2 / (power + 2)
         *   power = (2 / roughness^4) - 2
         *
         * Metallic factor is used as ks directly — 'tis the best
         * we can do without an actual environment/reflection map.
         */
        if(pbr->roughness_factor < 1.0f) {
            float r4    = pbr->roughness_factor * pbr->roughness_factor * pbr->roughness_factor * pbr->roughness_factor;
            float power = (2.0f / r4) - 2.0f;

            if(power < 1.0f)
                power = 1.0f;

            mat->ks    = BrFloatToScalar(pbr->metallic_factor);
            mat->power = BrFloatToScalar(power);
            mat->kd    = BrFloatToScalar(1.0f - pbr->metallic_factor * 0.5f);
            mat->ka    = BrFloatToScalar(0.1f);
        } else {
            mat->ks    = BrFloatToScalar(0.0f);
            mat->power = BrFloatToScalar(0.0f);
            mat->kd    = BrFloatToScalar(0.8f);
            mat->ka    = BrFloatToScalar(0.2f);
        }
    }

    if(mat->bump_map != NULL)
        fill_normal_transform(mat, &material->normal_texture, base);

    /*
     * Alpha mode.
     */
    switch(material->alpha_mode) {
        case cgltf_alpha_mode_blend:
        case cgltf_alpha_mode_mask:
            mat->flags |= BR_MATF_BLEND;
            break;
        case cgltf_alpha_mode_opaque:
        default:
            break;
    }
}

static void fill_br_material(br_material *mat, const cgltf_brender_material *br_material, const cgltf_material *material,
                             const cgltf_data *data, br_pixelmap **pixelmaps)
{
    fill_normal_texture(mat, material, data, pixelmaps);

    if(br_material->identifier != NULL) {
        mat->identifier = BrResStrDup(mat, br_material->identifier);
    }

    mat->colour = BR_COLOUR_RGBA((br_uint_8)(br_material->colour[0] * 255.0f), (br_uint_8)(br_material->colour[1] * 255.0f),
                                 (br_uint_8)(br_material->colour[2] * 255.0f), 255);

    mat->opacity = (br_uint_8)(br_material->opacity * 255.0f);
    mat->ka      = BrFloatToScalar(br_material->ka);
    mat->kd      = BrFloatToScalar(br_material->kd);
    mat->ks      = BrFloatToScalar(br_material->ks);
    mat->power   = BrFloatToScalar(br_material->power);

    mat->flags = (br_uint_32)br_material->flags;
    mat->mode  = (br_uint_32)br_material->mode;

    mat->map_transform.m[0][0] = BrFloatToScalar(br_material->map_transform[0]);
    mat->map_transform.m[0][1] = BrFloatToScalar(br_material->map_transform[1]);
    mat->map_transform.m[1][0] = BrFloatToScalar(br_material->map_transform[2]);
    mat->map_transform.m[1][1] = BrFloatToScalar(br_material->map_transform[3]);
    mat->map_transform.m[2][0] = BrFloatToScalar(br_material->map_transform[4]);
    mat->map_transform.m[2][1] = BrFloatToScalar(br_material->map_transform[5]);

    mat->index_base  = br_material->index_base;
    mat->index_range = br_material->index_range;

    if(br_material->colour_map != NULL) {
        mat->colour_map = pixelmaps[cgltf_image_index(data, br_material->colour_map)];
    }

    if(br_material->bump_map != NULL) {
        mat->bump_map = pixelmaps[cgltf_image_index(data, br_material->bump_map)];
    }

    if(br_material->has_bump_scale)
        mat->bump_scale = BrFloatToScalar(br_material->bump_scale);

    mat->bump_map_transform.m[0][0] = BrFloatToScalar(br_material->bump_map_transform[0]);
    mat->bump_map_transform.m[0][1] = BrFloatToScalar(br_material->bump_map_transform[1]);
    mat->bump_map_transform.m[1][0] = BrFloatToScalar(br_material->bump_map_transform[2]);
    mat->bump_map_transform.m[1][1] = BrFloatToScalar(br_material->bump_map_transform[3]);
    mat->bump_map_transform.m[2][0] = BrFloatToScalar(br_material->bump_map_transform[4]);
    mat->bump_map_transform.m[2][1] = BrFloatToScalar(br_material->bump_map_transform[5]);

    mat->bump_depth = BrScalarToFraction(BrFloatToScalar(br_material->bump_depth));

    if(br_material->screendoor != NULL) {
        mat->screendoor = pixelmaps[cgltf_image_index(data, br_material->screendoor)];
    }

    if(br_material->index_shade != NULL) {
        mat->index_shade = pixelmaps[cgltf_image_index(data, br_material->index_shade)];
    }

    if(br_material->index_blend != NULL) {
        mat->index_blend = pixelmaps[cgltf_image_index(data, br_material->index_blend)];
    }

    if(br_material->index_fog != NULL) {
        mat->index_fog = pixelmaps[cgltf_image_index(data, br_material->index_fog)];
    }

    mat->fog_min = BrFloatToScalar(br_material->fog_min);
    mat->fog_max = BrFloatToScalar(br_material->fog_max);

    mat->fog_colour = BR_COLOUR_RGBA((br_uint_8)(br_material->fog_colour[0] * 255.0f), (br_uint_8)(br_material->fog_colour[1] * 255.0f),
                                     (br_uint_8)(br_material->fog_colour[2] * 255.0f), 255);

    mat->subdivide_tolerance = br_material->subdivide_tolerance;
    mat->depth_bias          = br_material->depth_bias;
}

static void read_actor_matrix(br_actor *a, const cgltf_node *node)
{
    /*
     * FIXME: We can't differentiate between (BR_TRANSFORM_LOOK_UP, BR_TRANSFORM_MATRIX34,
     *  and BR_TRANSFORM_MATRIX34) and (BR_TRANSFORM_QUAT, BR_TRANSFORM_EULER).
     */

    /*
     * If the node has a matrix, use BR_TRANSFORM_MATRIX34;
     */
    if(node->has_matrix) {
        br_matrix4 mat44;
        a->t.type = BR_TRANSFORM_MATRIX34;

        for(int m_j = 0; m_j < 4; ++m_j) {
            for(int m_i = 0; m_i < 4; ++m_i) {
                mat44.m[m_j][m_i] = BrFloatToScalar(node->matrix[(m_j * 4) + m_i]);
            }
        }

        BrMatrix34Copy4(&a->t.t.mat, &mat44);
        return;
    }

    /*
     * If we only have a translation, use BR_TRANSFORM_TRANSLATION.
     */
    if(node->has_translation && !node->has_rotation && !node->has_scale) {
        a->t.type = BR_TRANSFORM_TRANSLATION;

        a->t.t.translate.t.v[0] = BrFloatToScalar(node->translation[0]);
        a->t.t.translate.t.v[1] = BrFloatToScalar(node->translation[1]);
        a->t.t.translate.t.v[2] = BrFloatToScalar(node->translation[2]);
        return;
    }

    /*
     * If we only have a rotation, use BR_TRANSFORM_QUAT.
     */
    if(!node->has_translation && node->has_rotation && !node->has_scale) {
        a->t.type = BR_TRANSFORM_QUAT;

        a->t.t.quat.q.x = BrFloatToScalar(node->rotation[0]);
        a->t.t.quat.q.y = BrFloatToScalar(node->rotation[1]);
        a->t.t.quat.q.z = BrFloatToScalar(node->rotation[2]);
        a->t.t.quat.q.w = BrFloatToScalar(node->rotation[3]);
        return;
    }

    /*
     * If we have a combination, generate a matrix.
     *
     * Note that our exporter will never produce this.
     */
    if(node->has_translation || node->has_rotation || node->has_scale) {
        br_vector3  trn, scale;
        br_matrix34 rot;

        if(node->has_translation) {
            trn.v[0] = BrFloatToScalar(node->translation[0]);
            trn.v[1] = BrFloatToScalar(node->translation[1]);
            trn.v[2] = BrFloatToScalar(node->translation[2]);
        } else {
            trn.v[0] = BR_SCALAR(0);
            trn.v[1] = BR_SCALAR(0);
            trn.v[2] = BR_SCALAR(0);
        }

        if(node->has_rotation) {
            br_quat q;
            q.x = BrFloatToScalar(node->rotation[0]);
            q.y = BrFloatToScalar(node->rotation[1]);
            q.z = BrFloatToScalar(node->rotation[2]);
            q.w = BrFloatToScalar(node->rotation[3]);
            BrQuatToMatrix34(&rot, &q);
        } else {
            BrMatrix34Identity(&rot);
        }

        if(node->has_scale) {
            scale.v[0] = BrFloatToScalar(node->scale[0]);
            scale.v[1] = BrFloatToScalar(node->scale[1]);
            scale.v[2] = BrFloatToScalar(node->scale[2]);
        } else {
            scale.v[0] = BR_SCALAR(1);
            scale.v[1] = BR_SCALAR(1);
            scale.v[2] = BR_SCALAR(1);
        }

        /*
         * 3.5.3 Transformations
         * To compose the local transformation matrix, TRS properties MUST be converted
         * to matrices and postmultiplied in the T * R * S order; first the scale is applied
         * to the vertices, then the rotation, and then the translation.
         */
        a->t.type = BR_TRANSFORM_MATRIX34;
        BrMatrix34Scale(&a->t.t.mat, scale.v[0], scale.v[1], scale.v[2]);
        BrMatrix34Post(&a->t.t.mat, &rot);
        BrMatrix34PostTranslate(&a->t.t.mat, trn.v[0], trn.v[1], trn.v[2]);
        return;
    }

    /*
     * Anything else, BR_TRANSFORM_IDENTITY.
     */
    a->t.type = BR_TRANSFORM_IDENTITY;
}

static void fill_actor(br_actor *actor, const cgltf_node *node, const cgltf_data *data, br_material **materials, br_model **models)
{
    if(node->name != NULL) {
        actor->identifier = BrResStrDup(actor, node->name);
    }

    read_actor_matrix(actor, node);

    /*
     * BR_actors carries the actor state a node has no field for; see
     * cgltf_brender.h. A node without the extension keeps the
     * BR_RSTYLE_DEFAULT that BrActorAllocate() left in the field.
     */
    if(node->has_brender_actor) {
        actor->render_style = (br_uint_8)node->brender_actor.render_style;
    }

    if(node->brender_material != NULL) {
        actor->material = materials[node->brender_material - data->brender_materials];
    }

    if(node->mesh != NULL) {
        actor->model = models[cgltf_mesh_index(data, node->mesh)];
    }
}

static br_actor *create_empty_actor(const cgltf_node *node)
{
    br_uint_8 actor_type = BR_ACTOR_NONE;

    /*
     * FIXME: What to do if multiple conditions are true?
     */
    if(node->brender_light != NULL) {
        /* FIXME: Do I handle regular lights too? */
        actor_type = BR_ACTOR_LIGHT;
    } else if(node->camera != NULL) {
        actor_type = BR_ACTOR_CAMERA;
    } else if(node->mesh != NULL) {
        actor_type = BR_ACTOR_MODEL;
    }

    return BrActorAllocate(actor_type, NULL);
}

static void fill_light(br_light *light_data, const cgltf_brender_light *light)
{
    if(light->identifier != NULL) {
        light_data->identifier = BrResStrDup(light_data, light->identifier);
    }

    switch(light->type) {
        default:
        case cgltf_brender_light_type_direct:
            light_data->type = BR_LIGHT_DIRECT;
            break;
        case cgltf_brender_light_type_point:
            light_data->type = BR_LIGHT_POINT;
            break;
        case cgltf_brender_light_type_spot:
            light_data->type = BR_LIGHT_SPOT;
            break;
        case cgltf_brender_light_type_ambient:
            light_data->type = BR_LIGHT_AMBIENT;
            break;
    }

    if(light->view_space) {
        light_data->type |= BR_LIGHT_VIEW;
    }

    if(light->linear_falloff) {
        light_data->type |= BR_LIGHT_LINEAR_FALLOFF;
    }

    light_data->colour = BR_COLOUR_RGBA((br_uint_8)(light->colour[0] * 255.0f), (br_uint_8)(light->colour[1] * 255.0f),
                                        (br_uint_8)(light->colour[2] * 255.0f), 255);

    light_data->attenuation_c = BrFloatToScalar(light->attenuation_c);
    light_data->attenuation_l = BrFloatToScalar(light->attenuation_l);
    light_data->attenuation_q = BrFloatToScalar(light->attenuation_q);

    light_data->cone_outer = BrFloatToScalar(light->cone_outer);
    light_data->cone_inner = BrFloatToScalar(light->cone_inner);

    light_data->radius_outer = BrFloatToScalar(light->radius_outer);
    light_data->radius_inner = BrFloatToScalar(light->radius_inner);

    if(light->regions_count > 0) {
        light_data->volume.falloff_distance = BrFloatToScalar(light->falloff_distance);
        light_data->volume.nregions         = light->regions_count;
        light_data->volume.regions = BrResAllocate(light_data, sizeof(*light_data->volume.regions) * light->regions_count, BR_MEMORY_OBJECT_DATA);

        for(cgltf_size i = 0; i < light->regions_count; ++i) {
            const cgltf_brender_light_region *region = light->regions + i;
            br_convex_region                 *out    = light_data->volume.regions + i;

            out->nplanes = region->planes_count;
            out->planes  = BrResAllocate(light_data->volume.regions, sizeof(*out->planes) * region->planes_count, BR_MEMORY_OBJECT_DATA);

            for(cgltf_size j = 0; j < region->planes_count; ++j)
                for(int k = 0; k < 4; ++k)
                    out->planes[j].v[k] = BrFloatToScalar(region->planes[j][k]);
        }
    }
}

static void fill_camera(br_camera *camera_data, const cgltf_camera *camera)
{
    switch(camera->type) {
        default:
        case cgltf_camera_type_perspective:
            camera_data->type = BR_CAMERA_PERSPECTIVE_FOV;

            if(camera->data.perspective.has_aspect_ratio) {
                camera_data->aspect = BrFloatToScalar(camera->data.perspective.aspect_ratio);
            }

            camera_data->field_of_view = BrRadianToAngle(camera->data.perspective.yfov);
            camera_data->hither_z      = BrFloatToScalar(camera->data.perspective.znear);

            if(camera->data.perspective.has_zfar) {
                camera_data->yon_z = BrFloatToScalar(camera->data.perspective.zfar);
            } else {
                // FIXME: this good enough?
                camera_data->yon_z = BR_ADD(camera_data->hither_z, BR_SCALAR(1.0f));
            }

            break;
        case cgltf_camera_type_orthographic:
            camera_data->type = BR_CAMERA_PARALLEL;

            camera_data->width    = BrFloatToScalar(camera->data.orthographic.xmag);
            camera_data->height   = BrFloatToScalar(camera->data.orthographic.ymag);
            camera_data->hither_z = BrFloatToScalar(camera->data.orthographic.znear);
            camera_data->yon_z    = BrFloatToScalar(camera->data.orthographic.zfar);
            break;
    }
}

/* ------------------------------------------------------------------ */
/* File-level validation.                                             */
/* ------------------------------------------------------------------ */

/*
 * The glTF primitive modes this loader can turn into BRender faces.
 *
 * Anything else - points, lines, line strips and loops - has no face
 * representation at all. The switch in filter_primitive_attributes() used to
 * fall through to a zero-sized primitive for those, and a zero-sized primitive
 * is not an empty mesh: create_model() returns NULL, br_actor::model is left
 * NULL, and the renderer then inherits v1db.default_model down the hierarchy
 * - so the actor drew BRender's two-unit default cube
 * in place of the geometry in the file. That is a
 * substitution, not a refusal, and it is silent: the caller sees a scene that
 * loaded and rendered.
 */
static const char *const primitive_mode_names[] = {
    "POINTS", "LINES", "LINE_LOOP", "LINE_STRIP", "TRIANGLES", "TRIANGLE_STRIP", "TRIANGLE_FAN",
};

static const char *primitive_mode_name(cgltf_primitive_type type)
{
    /* cgltf_primitive_type_points is glTF mode 0, so the enum value is the mode plus one. */
    if(type < cgltf_primitive_type_points || type > cgltf_primitive_type_triangle_fan)
        return "unknown";

    return primitive_mode_names[type - cgltf_primitive_type_points];
}

static br_boolean primitive_mode_supported(cgltf_primitive_type type)
{
    return type == cgltf_primitive_type_triangles || type == cgltf_primitive_type_triangle_strip || type == cgltf_primitive_type_triangle_fan;
}

static br_error check_primitive_modes(const cgltf_data *data)
{
    for(br_size_t m = 0; m < data->meshes_count; ++m) {
        const cgltf_mesh *mesh = data->meshes + m;

        for(br_size_t p = 0; p < mesh->primitives_count; ++p) {
            const cgltf_primitive *prim = mesh->primitives + p;

            if(primitive_mode_supported(prim->type))
                continue;

            if(prim->type == cgltf_primitive_type_invalid) {
                BrLogError("GLTF",
                           "mesh \"%s\" primitive %lu has an unrecognised glTF mode (not 0..6), which this loader cannot build faces "
                           "from; only TRIANGLES, TRIANGLE_STRIP and TRIANGLE_FAN are supported",
                           mesh->name != NULL ? mesh->name : "<unnamed>", (unsigned long)p);
            } else {
                BrLogError("GLTF",
                           "mesh \"%s\" primitive %lu has glTF mode %d (%s), which this loader cannot build faces from; only TRIANGLES, "
                           "TRIANGLE_STRIP and TRIANGLE_FAN are supported",
                           mesh->name != NULL ? mesh->name : "<unnamed>", (unsigned long)p, (int)prim->type - 1, primitive_mode_name(prim->type));
            }

            return BRE_FAIL;
        }
    }

    return BRE_OK;
}

static br_boolean primitive_has_position(const cgltf_primitive *prim)
{
    for(br_size_t a = 0; a < prim->attributes_count; ++a) {
        if(prim->attributes[a].type == cgltf_attribute_type_position)
            return BR_TRUE;
    }

    return BR_FALSE;
}

/*
 * filter_primitive_attributes() takes the primitive's vertex count from its
 * first attribute, so a primitive with no attributes at all reads past the end
 * of that array, and create_model() takes every vertex's position from its
 * POSITION attribute, so a primitive without one is built with every vertex
 * where BrModelAllocate() left it - at the origin, all of them. glTF requires
 * an attributes object with at least one property in it, and requires POSITION
 * to be that property; the parser enforces neither.
 */
static br_error check_primitive_attributes(const cgltf_data *data)
{
    for(br_size_t m = 0; m < data->meshes_count; ++m) {
        const cgltf_mesh *mesh = data->meshes + m;

        for(br_size_t p = 0; p < mesh->primitives_count; ++p) {
            const cgltf_primitive *prim = mesh->primitives + p;

            if(prim->attributes_count == 0) {
                BrLogError("GLTF",
                           "mesh \"%s\" primitive %lu has no attributes; its vertex count is taken from the first of them, so a "
                           "primitive with none is read past the end of the array",
                           mesh->name != NULL ? mesh->name : "<unnamed>", (unsigned long)p);
                return BRE_FAIL;
            }

            if(!primitive_has_position(prim)) {
                BrLogError("GLTF",
                           "mesh \"%s\" primitive %lu has no POSITION attribute; every vertex's position is read from it, so a "
                           "primitive without one is built with every vertex at the origin",
                           mesh->name != NULL ? mesh->name : "<unnamed>", (unsigned long)p);
                return BRE_FAIL;
            }
        }
    }

    return BRE_OK;
}

/*
 * Every attribute of a primitive is read up to the first one's count:
 * filter_primitive_attributes() sizes the model's vertices from attributes[0]
 * and create_model() then reads each attribute once per vertex. An attribute
 * with fewer elements than the first is therefore read past its own end, into
 * whatever the allocator left after it. glTF requires the counts to be equal;
 * the parser does not compare them.
 */
static br_error check_primitive_attribute_counts(const cgltf_data *data)
{
    for(br_size_t m = 0; m < data->meshes_count; ++m) {
        const cgltf_mesh *mesh = data->meshes + m;

        for(br_size_t p = 0; p < mesh->primitives_count; ++p) {
            const cgltf_primitive *prim  = mesh->primitives + p;
            br_size_t              count = prim->attributes_count > 0 ? prim->attributes[0].data->count : 0;

            for(br_size_t a = 1; a < prim->attributes_count; ++a) {
                if(prim->attributes[a].data->count == count)
                    continue;

                BrLogError("GLTF",
                           "mesh \"%s\" primitive %lu attribute %lu has %lu elements where its first attribute has %lu; every "
                           "attribute is read once per vertex, so the shorter one is read past its end",
                           mesh->name != NULL ? mesh->name : "<unnamed>", (unsigned long)p, (unsigned long)a,
                           (unsigned long)prim->attributes[a].data->count, (unsigned long)count);
                return BRE_FAIL;
            }
        }
    }

    return BRE_OK;
}

/*
 * The count that sizes a model is the primitive's index count, or its first
 * attribute's vertex count when it has no indices, and create_model() fills the
 * model by stepping that same count: three at a time for TRIANGLES, and one at
 * a time for a strip or a fan. The face count it is sized by has to agree with
 * that step, and glTF requires that it does - a multiple of three for
 * TRIANGLES, at least three for a strip or a fan - but nothing enforces either.
 * A count that disagrees is filled past the end of the face array (four indices
 * size one face and fill two), or sizes it from a face count that underflowed,
 * which create_model() sees as too large and refuses, leaving the actor with no
 * model and the renderer's default cube in its place.
 */
static br_error check_primitive_counts(const cgltf_data *data)
{
    for(br_size_t m = 0; m < data->meshes_count; ++m) {
        const cgltf_mesh *mesh = data->meshes + m;

        for(br_size_t p = 0; p < mesh->primitives_count; ++p) {
            const cgltf_primitive *prim = mesh->primitives + p;
            br_size_t              count;

            /*
             * check_primitive_modes() refuses an unsupported mode, and
             * check_primitive_attributes() refuses a primitive with no
             * attributes.
             */
            if(!primitive_mode_supported(prim->type) || prim->attributes_count == 0)
                continue;

            count = prim->indices != NULL ? prim->indices->count : prim->attributes[0].data->count;

            switch(prim->type) {
                case cgltf_primitive_type_triangles:
                    if(count % 3 != 0) {
                        BrLogError("GLTF",
                                   "mesh \"%s\" primitive %lu has %lu %s, which is not a multiple of three; a TRIANGLES primitive is "
                                   "sized for count/3 faces and filled three at a time, so it is filled with one face more than it was "
                                   "sized for",
                                   mesh->name != NULL ? mesh->name : "<unnamed>", (unsigned long)p, (unsigned long)count,
                                   prim->indices != NULL ? "indices" : "vertices");
                        return BRE_FAIL;
                    }

                    if(count == 0) {
                        BrLogError("GLTF",
                                   "mesh \"%s\" primitive %lu has a count of zero; a TRIANGLES primitive is sized for count/3 faces, so it "
                                   "builds no model at all and the renderer draws its default cube in the actor's place",
                                   mesh->name != NULL ? mesh->name : "<unnamed>", (unsigned long)p);
                        return BRE_FAIL;
                    }
                    break;

                case cgltf_primitive_type_triangle_strip:
                case cgltf_primitive_type_triangle_fan:
                    if(count < 3) {
                        BrLogError("GLTF",
                                   "mesh \"%s\" primitive %lu has a count of %lu, fewer than the three a %s needs; its face count is that "
                                   "count less two, which underflowed",
                                   mesh->name != NULL ? mesh->name : "<unnamed>", (unsigned long)p, (unsigned long)count,
                                   primitive_mode_name(prim->type));
                        return BRE_FAIL;
                    }
                    break;

                default:
                    break;
            }
        }
    }

    return BRE_OK;
}

/*
 * A face's vertices are indices into the primitive's own attributes, offset into
 * the model by the vertices of the primitives before it (create_model()), so an
 * index past the last of them names a vertex that does not exist. BRender's
 * model preparation refuses such a model outright - "face references invalid
 * vertex" - which makes a file that has one abort the caller from inside the
 * renderer rather than fail to load. glTF requires every index to name a
 * vertex, and cgltf's own validator checks it, but this loader does not call
 * that. Only an indexed primitive can go wrong: without an index accessor a
 * face's vertices are the vertex numbers themselves.
 */
static br_error check_primitive_index_ranges(const cgltf_data *data)
{
    for(br_size_t m = 0; m < data->meshes_count; ++m) {
        const cgltf_mesh *mesh = data->meshes + m;

        for(br_size_t p = 0; p < mesh->primitives_count; ++p) {
            const cgltf_primitive *prim = mesh->primitives + p;
            br_size_t              nvertices;

            if(prim->indices == NULL || prim->attributes_count == 0)
                continue;

            nvertices = prim->attributes[0].data->count;

            for(br_size_t i = 0; i < prim->indices->count; ++i) {
                br_size_t index = cgltf_accessor_read_index(prim->indices, i);

                if(index < nvertices)
                    continue;

                BrLogError("GLTF",
                           "mesh \"%s\" primitive %lu index %lu is vertex %lu, past the %lu vertices the primitive has; the renderer "
                           "refuses a model whose faces name vertices it does not have",
                           mesh->name != NULL ? mesh->name : "<unnamed>", (unsigned long)p, (unsigned long)i, (unsigned long)index,
                           (unsigned long)nvertices);
                return BRE_FAIL;
            }
        }
    }

    return BRE_OK;
}

/*
 * The glTF extensions this loader implements - that is, the ones whose state
 * reaches a br_* structure. cgltf parsing an extension is not the same thing:
 * cgltf resolves KHR_lights_punctual into cgltf_node::light and this loader
 * never reads that field, so a file carrying its lights only there would lose
 * them without a word.
 */
static const char *const supported_extensions[] = {
    "BR_actors",
    "BR_lights",
    "BR_materials",
    "KHR_texture_transform",
};

static br_boolean extension_supported(const char *name)
{
    for(size_t i = 0; i < BR_ASIZE(supported_extensions); ++i) {
        if(BrStrCmp(name, supported_extensions[i]) == 0)
            return BR_TRUE;
    }

    return BR_FALSE;
}

static br_error check_extensions(const cgltf_data *data)
{
    /*
     * extensionsRequired is a promise by the file that it cannot be read
     * without the named extensions. One we cannot honour makes the file
     * unrenderable, which is what the field is for, so it is an error rather
     * than something to render around.
     */
    for(br_size_t i = 0; i < data->extensions_required_count; ++i) {
        if(extension_supported(data->extensions_required[i]))
            continue;

        BrLogError("GLTF",
                   "file requires glTF extension \"%s\", which this loader does not implement; refusing to load rather than rendering "
                   "the file without it",
                   data->extensions_required[i]);
        return BRE_FAIL;
    }

    /*
     * extensionsUsed is only a statement of what the file contains. An optional
     * extension may be ignored - but saying so is the difference between
     * ignoring it and losing it.
     */
    for(br_size_t i = 0; i < data->extensions_used_count; ++i) {
        if(extension_supported(data->extensions_used[i]))
            continue;

        BrLogInfo("GLTF", "ignoring glTF extension \"%s\": the file does not require it and this loader does not implement it",
                  data->extensions_used[i]);
    }

    return BRE_OK;
}

/*
 * The BR_materials root array replaces the material table, and glTF's own
 * primitive.material is then read as an index into it (create_model()). In
 * files this writer produces the two arrays are parallel and of equal length,
 * and cgltf has already checked the reference against glTF's own materials
 * array, so only the BR table's shorter length can put the index out of range.
 * That index would read past results->materials and crash model preparation.
 */
static br_error check_material_references(const cgltf_data *data)
{
    if(data->brender_materials_count == 0)
        return BRE_OK;

    for(br_size_t m = 0; m < data->meshes_count; ++m) {
        const cgltf_mesh *mesh = data->meshes + m;

        for(br_size_t p = 0; p < mesh->primitives_count; ++p) {
            const cgltf_primitive *prim = mesh->primitives + p;
            br_size_t              index;

            if(prim->material == NULL)
                continue;

            index = cgltf_material_index(data, prim->material);

            if(index >= data->brender_materials_count) {
                BrLogError("GLTF",
                           "mesh \"%s\" primitive %lu references material %lu, past the %lu in extensions.BR_materials.materials; "
                           "a file carrying BR_materials reads primitive.material as an index into that array",
                           mesh->name != NULL ? mesh->name : "<unnamed>", (unsigned long)p, (unsigned long)index,
                           (unsigned long)data->brender_materials_count);
                return BRE_FAIL;
            }
        }
    }

    return BRE_OK;
}

static br_error check_actor_styles(const cgltf_data *data)
{
    for(br_size_t i = 0; i < data->nodes_count; ++i) {
        const cgltf_node *node = data->nodes + i;
        cgltf_int         style;

        if(!node->has_brender_actor)
            continue;

        style = node->brender_actor.render_style;

        if(style < BR_RSTYLE_DEFAULT || style >= BR_RSTYLE_MAX) {
            BrLogError("GLTF", "node \"%s\" has BR_actors.render_style %d, which is not a render style",
                       node->name != NULL ? node->name : "<unnamed>", (int)style);
            return BRE_FAIL;
        }
    }

    return BRE_OK;
}

/*
 * A buffer view is a window into its buffer. Every read through one starts at
 * cgltf_buffer_view_data()'s pointer, and glTF requires the view to lie inside
 * the buffer, but the parser does not enforce it, so check it before the
 * buffers are loaded. The writer cannot produce an out-of-range view; a
 * hand-written or third-party file can.
 */
static br_error check_buffer_views(const cgltf_data *data)
{
    for(br_size_t i = 0; i < data->buffer_views_count; ++i) {
        const cgltf_buffer_view *view   = data->buffer_views + i;
        const cgltf_buffer      *buffer = view->buffer;

        if(view->offset <= buffer->size && view->size <= buffer->size - view->offset)
            continue;

        BrLogError("GLTF",
                   "buffer view %lu (\"%s\") is %lu bytes at offset %lu in buffer %lu, which holds %lu bytes; every read through the "
                   "view starts at that offset, so the bytes past the end of the buffer would be read as the view's",
                   (unsigned long)i, view->name != NULL ? view->name : "<unnamed>", (unsigned long)view->size, (unsigned long)view->offset,
                   (unsigned long)cgltf_buffer_index(data, buffer), (unsigned long)buffer->size);
        return BRE_FAIL;
    }

    return BRE_OK;
}

/*
 * The check above bounds the view, not what an accessor reaches into it: the
 * accessor's own offset and stride address its elements, and a sparse
 * accessor's two views are read the same way.
 */
static br_error check_accessor_ranges(const cgltf_data *data)
{
    for(br_size_t i = 0; i < data->accessors_count; ++i) {
        const cgltf_accessor    *accessor     = data->accessors + i;
        const cgltf_buffer_view *view         = accessor->buffer_view;
        cgltf_size               element_size = cgltf_calc_size(accessor->type, accessor->component_type);

        if(view != NULL && accessor->count > 0) {
            cgltf_size required = accessor->offset + accessor->stride * (accessor->count - 1) + element_size;

            if(required > view->size) {
                BrLogError("GLTF",
                           "accessor %lu reaches %lu bytes into buffer view %lu, which holds %lu; its offset and stride step past the end "
                           "of the view, so the bytes past the end of the buffer would be read as its elements",
                           (unsigned long)i, (unsigned long)required, (unsigned long)cgltf_buffer_view_index(data, view),
                           (unsigned long)view->size);
                return BRE_FAIL;
            }
        }

        if(accessor->is_sparse) {
            const cgltf_accessor_sparse *sparse     = &accessor->sparse;
            cgltf_size                   index_size = cgltf_component_size(sparse->indices_component_type);
            cgltf_size                   indices    = sparse->indices_byte_offset + index_size * sparse->count;
            cgltf_size values = sparse->values_byte_offset + (sparse->count > 0 ? accessor->stride * (sparse->count - 1) + element_size : 0);

            if(indices > sparse->indices_buffer_view->size) {
                BrLogError("GLTF",
                           "accessor %lu's sparse indices reach %lu bytes into buffer view %lu, which holds %lu; they are read at that "
                           "byte offset, so the bytes past the end of the buffer would be read as them",
                           (unsigned long)i, (unsigned long)indices, (unsigned long)cgltf_buffer_view_index(data, sparse->indices_buffer_view),
                           (unsigned long)sparse->indices_buffer_view->size);
                return BRE_FAIL;
            }

            if(values > sparse->values_buffer_view->size) {
                BrLogError("GLTF",
                           "accessor %lu's sparse values reach %lu bytes into buffer view %lu, which holds %lu; they are read at that "
                           "byte offset, so the bytes past the end of the buffer would be read as them",
                           (unsigned long)i, (unsigned long)values, (unsigned long)cgltf_buffer_view_index(data, sparse->values_buffer_view),
                           (unsigned long)sparse->values_buffer_view->size);
                return BRE_FAIL;
            }
        }
    }

    return BRE_OK;
}

br_fmt_results *BR_PUBLIC_ENTRY BrFmtGLTFActorLoadMany(const char *name, const br_gltf_options *options)
{
    cgltf_data         *data;
    br_gltf_load_state *state;
    br_fmt_results     *results;
    const char         *base_path;

    // clang-format off
    cgltf_options opts = {
        .type   = cgltf_file_type_invalid,
        .memory = (cgltf_memory_options){
            .alloc_func = cgltf_alloc_br,
            .free_func  = cgltf_free_br,
        },
        .file = (cgltf_file_options){
            .read    = cgltf_load_brfile,
            .release = cgltf_release_brfile,
        },
    };
    // clang-format on

    /*
     * Use default options if none is supplied
     */
    if(options == NULL) {
        options = &_BrDefaultGLTFOptions;
    }

    state = BrResAllocate(NULL, sizeof(br_gltf_load_state), BR_MEMORY_SCRATCH);
    BrMemSet(state, 0, sizeof(br_gltf_load_state));

    base_path = options->base_path;
    if(base_path == NULL || base_path[0] == '\0') {
        base_path = ".";
    }
    base_path        = BrResSprintf(state, "%s/", base_path);
    state->base_path = base_path;

    opts.memory.user_data = state;

    if(cgltf_parse_file(&opts, name, &data) != cgltf_result_success)
        goto fail;

    state->data    = data;
    state->options = options;

    /*
     * The checks below are pure and each refuses the file it names before
     * any state is built, so a file that cannot be loaded faithfully never
     * gets part-way in. check_primitive_index_ranges() reads the index
     * values out of the buffers, so it runs once cgltf_load_buffers() has
     * loaded them.
     */
    if(check_extensions(data) != BRE_OK || check_primitive_modes(data) != BRE_OK || check_primitive_attributes(data) != BRE_OK ||
       check_primitive_attribute_counts(data) != BRE_OK || check_primitive_counts(data) != BRE_OK || check_material_references(data) != BRE_OK ||
       check_actor_styles(data) != BRE_OK || check_buffer_views(data) != BRE_OK || check_accessor_ranges(data) != BRE_OK)
        goto fail;

    if(cgltf_load_buffers(&opts, data, base_path) != cgltf_result_success)
        goto fail;

    /*
     * The check that reads the index values, and so can only run now.
     */
    if(check_primitive_index_ranges(data) != BRE_OK)
        goto fail;

    /*
     * Allocate things.
     */
    results = BrResAllocate(state, sizeof(br_fmt_results), BR_MEMORY_FMT_RESULTS); /* NB: Detached later.*/
    BrMemSet(results, 0, sizeof(br_fmt_results));

    state->results = results;

    results->nmodels = data->meshes_count;
    results->models  = BrResAllocate(results, results->nmodels * sizeof(br_model *), BR_MEMORY_FMT_RESULTS);

    results->ncameras = data->cameras_count;
    results->cameras  = BrResAllocate(results, results->ncameras * sizeof(br_camera *), BR_MEMORY_FMT_RESULTS);

    /*
     * The light table has one entry per BR_lights entry. The KHR light array
     * is a parallel sidecar the writer emits and this reader never reads, so
     * sizing from it produced a table whose entries no node necessarily
     * filled.
     */
    results->nlights = data->brender_lights_count;
    results->lights  = BrResAllocate(results, results->nlights * sizeof(br_light *), BR_MEMORY_FMT_RESULTS);

    if(data->brender_materials_count > 0) {
        results->nmaterials = data->brender_materials_count;
    } else {
        results->nmaterials = data->materials_count;
    }
    results->materials = BrResAllocate(results, results->nmaterials * sizeof(br_material *), BR_MEMORY_FMT_RESULTS);

    results->npixelmaps = data->images_count;
    results->pixelmaps  = BrResAllocate(results, results->npixelmaps * sizeof(br_pixelmap *), BR_MEMORY_FMT_RESULTS);

    results->nactors = data->scene->nodes_count;
    results->actors  = BrResAllocate(results, results->nactors * sizeof(br_actor *), BR_MEMORY_FMT_RESULTS);

    state->all_actors = BrResAllocate(state, data->nodes_count * sizeof(br_actor *), BR_MEMORY_SCRATCH);

    /*
     * Create the pixelmaps.
     *
     * Post: state->results->pixelmaps is filled.
     */
    for(br_size_t i = 0; i < data->images_count; ++i) {
        if(load_pixelmap(state, i, data->images + i, &results->pixelmaps[i]) != BRE_OK)
            goto fail;
    }

    /*
     * The pixelmaps were built onto state so that a failure would take them with it; they
     * are the result's now.
     */
    for(br_size_t i = 0; i < results->npixelmaps; ++i) {
        if(results->pixelmaps[i] != NULL)
            BrResAdd(results, BrResRemove(results->pixelmaps[i]));
    }

    /*
     * Create the materials.
     *
     * Post: state->results->materials filled.
     */
    if(data->brender_materials_count > 0) {
        for(br_size_t i = 0; i < data->brender_materials_count; ++i) {
            results->materials[i] = BrMaterialAllocate(NULL);
            fill_br_material(results->materials[i], data->brender_materials + i, i < data->materials_count ? data->materials + i : NULL,
                             data, results->pixelmaps);
        }
    } else {
        for(br_size_t i = 0; i < data->materials_count; ++i) {
            results->materials[i] = BrMaterialAllocate(NULL);
            fill_material(results->materials[i], data->materials + i, data, results->pixelmaps);
        }
    }

    for(br_size_t i = 0; i < data->meshes_count; ++i) {
        results->models[i] = create_model(data->meshes + i, state);
    }

    /*
     * Gather all the actors.
     *
     * Post: state->all_actors is filled, new actors created.
     */
    for(br_size_t i = 0; i < data->nodes_count; ++i) {
        state->all_actors[i] = create_empty_actor(data->nodes + i);
    }

    /*
     * Fill in the camera and light actors from the definition their node
     * references.
     *
     * We have to use the actor list for this as we need the type_data pointer and
     * cgltf_* struct doesn't have a backref to its node.
     *
     * Post: the camera and light actors' own type_data is filled.
     */
    for(br_size_t i = 0; i < data->nodes_count; ++i) {
        const cgltf_node *node = data->nodes + i;
        br_actor         *a    = state->all_actors[i];

        switch(a->type) {
            case BR_ACTOR_CAMERA:
                fill_camera(a->type_data, node->camera);
                break;

            case BR_ACTOR_LIGHT:
                /* FIXME: non-brender-lights? */
                fill_light(a->type_data, node->brender_light);

                /*
                 * Seems dodgy, but this is also what the 3ds importer does.
                 */
                BrLightEnable(a);
                break;
        }
    }

    /*
     * Build the hierarchy (in reverse to maintain order).
     *
     * Post: all actor parent/child relationships are created.
     */
    for(br_size_t i = 0; i < data->nodes_count; ++i) {
        const cgltf_node *node = data->nodes + i;
        for(br_size_t c = 0; c < node->children_count; ++c) {
            BrActorAdd(state->all_actors[i], state->all_actors[cgltf_node_index(data, node->children[node->children_count - c - 1])]);
        }
    }

    /*
     * Fill-in the actors.
     *
     * Pre:  results->materials is set.
     * Post: br_actor::identifier is set, if necessary.
     *       br_actor::t is set.
     */
    for(br_size_t i = 0; i < data->nodes_count; ++i) {
        fill_actor(state->all_actors[i], data->nodes + i, data, results->materials, results->models);
    }

    /*
     * Build the camera table.
     *
     * Post: results->cameras is filled, one br_camera per camera in the file. A
     *       camera no node references has no actor behind it, so it is built
     *       here rather than aliased from one.
     */
    for(br_size_t i = 0; i < results->ncameras; ++i) {
        results->cameras[i] = BrResAllocate(results, sizeof(br_camera), BR_MEMORY_CAMERA);
        BrMemSet(results->cameras[i], 0, sizeof(br_camera));
        fill_camera(results->cameras[i], data->cameras + i);
    }

    /*
     * Build the light table.
     *
     * Post: results->lights is filled, one br_light per BR_lights entry. A
     *       definition no node references has no actor behind it, so it is
     *       built here rather than aliased from one.
     */
    for(br_size_t i = 0; i < results->nlights; ++i) {
        results->lights[i] = BrResAllocate(results, sizeof(br_light), BR_MEMORY_LIGHT);
        BrMemSet(results->lights[i], 0, sizeof(br_light));
        fill_light(results->lights[i], data->brender_lights + i);
    }

    /*
     * Set the root actors.
     *
     * Post: results->actors is filled with the top-level actors.
     */
    for(br_size_t i = 0; i < data->scene->nodes_count; ++i) {
        results->actors[i] = state->all_actors[cgltf_node_index(data, data->scene->nodes[i])];
    }

    /*
     * Load animations, if present.
     *
     * Post: results->animation_sets and animation_instances are filled.
     */
    if(data->animations_count > 0) {
        br_animation_set *set = BrFmtGLTFAnimBuildSet(data, data->nodes_count, results);
        if(set != NULL) {
            br_animation_instance *inst = BrFmtGLTFAnimBuildInstance(set, state->all_actors, data->nodes_count, results);
            results->nanimation_sets    = 1;
            results->animation_sets     = BrResAllocate(results, sizeof(br_animation_set *), BR_MEMORY_FMT_RESULTS);
            results->animation_sets[0]  = set;

            if(inst != NULL) {
                results->nanimation_instances   = 1;
                results->animation_instances    = BrResAllocate(results, sizeof(br_animation_instance *), BR_MEMORY_FMT_RESULTS);
                results->animation_instances[0] = inst;
            }
        }
    }

    BrResRemove(results);
    BrResFree(state);
    return results;

fail:
    /*
     * Everything built so far is anchored to state, the pixelmaps included, so this frees
     * the lot.
     */
    BrResFree(state);
    return NULL;
}
