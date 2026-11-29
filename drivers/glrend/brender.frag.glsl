#version 430 core

#include "brender.common.glsl"
#include "common.glsl"

layout(location=0) in vec4 position;
layout(location=1) in vec3 normal;
layout(location=2) in vec2 uv;
layout(location=3) in vec4 colour;


layout(location=4) in mat3 vertexLighting;

layout(location=7) in vec3 rawPosition;
layout(location=8) in vec3 rawNormal;

layout(location=9) in float viewDistance;

layout(location=10) in vec4 tangent;

layout(location=0) out vec4 mainColour;

uniform sampler2D  main_texture;
uniform usampler2D index_texture;
uniform sampler2D  bump_texture;

/*
 * The surface's tangent frame, from the derivatives of the mapping: the frame
 * the height offset is measured in. The frame follows the interpolated normal on
 * a smoothly shaded triangle. The derivatives are the caller's, so that every
 * one of them is taken in the shader's uniform control flow.
 */
bool cotangentFrame(in vec3 dp1, in vec3 dp2, in vec2 duv1, in vec2 duv2, in vec3 n, out mat3 frame)
{
    /* Perspective interpolation can leave roundoff in an otherwise rank-one UV gradient. */
    float uvLengthSquared = max(dot(duv1, duv1), dot(duv2, duv2));
    if(!(abs(determinant(mat2(duv1, duv2))) > 1e-4 * uvLengthSquared))
        return false;

    vec3 dp2perp = cross(dp2, n);
    vec3 dp1perp = cross(n, dp1);
    vec3 t       = dp2perp * duv1.x + dp1perp * duv2.x;
    vec3 b       = dp2perp * duv1.y + dp1perp * duv2.y;

    float maxLengthSquared = max(dot(t, t), dot(b, b));
    if(!(maxLengthSquared > 0.0))
        return false;

    float invmax = inversesqrt(maxLengthSquared);

    frame = mat3(t * invmax, b * invmax, n);
    return abs(determinant(frame)) > 0.0;
}

/*
 * The mapping's orthonormal frame, from the derivatives it is built from: T is
 * its +U direction projected into the tangent plane, and B the side of it that
 * +V falls on, both unit length. A tangent-space normal map holds a direction in
 * a unit frame - glTF's TANGENT is normalised and its bitangent is cross(n, t) *
 * w - so this is the frame a baked normal is read in. cotangentFrame's columns
 * are the duals of these two and carry the mapping's scale, which is the unit
 * the offset is measured in; the frames coincide for a conformal mapping on a
 * front-facing fragment. It returns false where the mapping has no direction in
 * the tangent plane to build an axis from.
 */
bool orthonormalFrame(in vec3 dp1, in vec3 dp2, in vec2 duv1, in vec2 duv2, in vec3 n, out mat3 frame)
{
    float det             = determinant(mat2(duv1, duv2));
    float uvLengthSquared = max(dot(duv1, duv1), dot(duv2, duv2));

    /* Perspective interpolation can leave roundoff in an otherwise rank-one UV gradient. */
    if(!(abs(det) > 1e-4 * uvLengthSquared))
        return false;

    /* The UV gradients invert [dp1 dp2] = [dP/du dP/dv] * [duv1 duv2]. */
    vec3 dpdu = (dp1 * duv2.y - dp2 * duv1.y) / det;
    vec3 dpdv = (dp2 * duv1.x - dp1 * duv2.x) / det;

    vec3  t             = dpdu - n * dot(n, dpdu);
    float lengthSquared = dot(t, t);

    if(!(lengthSquared > 0.0) || isinf(lengthSquared))
        return false;

    t *= inversesqrt(lengthSquared);

    /* The sign is the -1 the mapping's own handedness supplies, from the unnormalised v. */
    frame = mat3(t, cross(n, t) * sign(dot(cross(n, t), dpdv)), n);
    return true;
}

/*
 * Whether a mapping's linear part can be inverted, which is what carrying the height
 * offset back to the colour map's co-ordinate and composing the vertex frame with the
 * bump map's chain both need. It is not enough that the determinant is not zero: the
 * reciprocal has to stay finite, and the mapping has to be conditioned enough that
 * inverting it means something.
 */
bool bumpTransformInvertible(mat2 transform)
{
    float det = abs(determinant(transform));
    float normSquared = dot(transform[0], transform[0]) + dot(transform[1], transform[1]);

    /* inverse() may reciprocate the determinant before multiplying the adjugate. */
    return det >= 1.17549435e-38 && !isinf(det) && det > 1e-4 * normSquared;
}

/*
 * The linear part of the chain the bump map is sampled through: applyBump() samples at
 * mapTransform(bumpMapTransform(surfaceUV)), so the bump map's own mapping acts first and
 * the surface's second. This is the matrix a bump-co-ordinate is expressed in, and its
 * inverse is what carries a model-space frame into it. Both mat2()s hold BRender's
 * row-vector matrices transposed and a product of two transposed matrices is the transposed
 * product, so what this returns is the transposed chain - which is the form the frame's
 * composition takes.
 */
mat2 bumpChainLinear()
{
    return mat2(map_transform) * mat2(bump_map_transform);
}

/*
 * The shading normal's frame: the vertex's own tangent where the model supplied
 * one, and the mapping's orthonormal frame where it did not. Returns false only
 * where there is no usable frame at all, so that the normal is left unperturbed
 * there rather than perturbed through an arbitrary frame.
 *
 * br_vertex::t is the frame of the *model's* UV, and the map is not sampled there: a
 * material that displaces its bump map samples it at the co-ordinate bumpChainLinear()
 * names. The texel is a direction in the frame of that co-ordinate, so the vertex's two
 * axes are carried back through the inverse of the chain:
 *
 *     [T_b, B_b] = [T_v, B_v] * inverse(bumpChainLinear())
 *
 * A translation or a positive uniform scale leaves that frame alone, a rotation turns it,
 * a shear moves its two axes apart, and a reflection reverses the side of T_b that B_b
 * falls on - which is why the handedness is taken from the composed pair (its sign) and
 * not from the vertex's w. The mapping's derivatives are already the frame of the sampled
 * co-ordinate; see orthonormalFrame().
 *
 * The derivatives are the caller's; see cotangentFrame().
 */
bool shadingFrame(in vec3 n, in vec4 vertexTangent, in vec3 dp1, in vec3 dp2, in vec2 duv1, in vec2 duv2, out mat3 frame)
{
    /*
     * w is the bitangent's sign and is interpolated, so a fragment between a
     * usable vertex and an unusable one carries a fraction. abs(w) > 0.5 takes
     * the vertex frame exactly when the interpolation is closer to a usable
     * vertex than to an unusable one; sign() rather than multiplying by w,
     * because a fraction is neither sign.
     *
     * The vertex frame is the model's own co-ordinate, which is the co-ordinate the map
     * is sampled at only for UV_SOURCE_MODEL. An environment or procedural co-ordinate
     * is generated from the fragment - the reflected eye or the position itself - so the
     * vertex tangent describes nothing the texel is written in, and the mapping's
     * derivatives are the only frame there is.
     */
    if(abs(vertexTangent.w) <= 0.5 || uv_source != UV_SOURCE_MODEL)
        return orthonormalFrame(dp1, dp2, duv1, duv2, n, frame);

    /*
     * The interpolated basis is not orthonormal even where every vertex's own is:
     * the tangent and the normal that were perpendicular at the corners are not
     * perpendicular between them, and the component the interpolated tangent
     * carries along the interpolated normal skews the frame, tilting the sampled
     * normal out of the surface's tangent plane. Project the tangent into that
     * plane first, then validate what the projection leaves, then normalise it.
     *
     * The projection's result stays un-normalised until the chain is composed, so
     * that the tangent is normalised once.
     */
    vec3  t             = vertexTangent.xyz - n * dot(n, vertexTangent.xyz);
    float lengthSquared = dot(t, t);

    if(!(lengthSquared > 0.0) || isinf(lengthSquared))
        return orthonormalFrame(dp1, dp2, duv1, duv2, n, frame);

    mat2 chain = bumpChainLinear();

    if(!bumpTransformInvertible(chain))
        return orthonormalFrame(dp1, dp2, duv1, duv2, n, frame);

    /*
     * The inverse's first column carries T_v and B_v onto the bump map's +U axis and its
     * second onto +V. B_v is the side of T_v that the vertex's w picks out.
     */
    mat2 inverseChain    = inverse(chain);
    vec3 vertexBitangent = cross(n, t) * sign(vertexTangent.w);
    vec3 frameTangent    = t * inverseChain[0].x + vertexBitangent * inverseChain[0].y;
    vec3 frameBitangent  = t * inverseChain[1].x + vertexBitangent * inverseChain[1].y;

    float frameLengthSquared = dot(frameTangent, frameTangent);

    if(!(frameLengthSquared > 0.0) || isinf(frameLengthSquared))
        return orthonormalFrame(dp1, dp2, duv1, duv2, n, frame);

    frameTangent *= inversesqrt(frameLengthSquared);

    /*
     * B is cross(n, T) again rather than the second axis the chain gave: a sheared chain
     * turns the tangent and leaves the frame a unit frame, so the texel keeps its angle
     * off the normal and only its axes turn. The composed pair only supplies the side.
     */
    frame = mat3(frameTangent, cross(n, frameTangent) * sign(dot(cross(n, frameTangent), frameBitangent)), n);
    return true;
}

/*
 * The bump map's texel: .xyz is the tangent-space normal and .a its height. The
 * derivatives belong to the unoffset co-ordinate, so the sampler picks the level
 * that co-ordinate would have chosen rather than one blurred by the offset.
 */
vec4 bumpTexel(in vec2 uv, in vec2 ddx, in vec2 ddy)
{
    return textureGrad(bump_texture, uv, ddx, ddy);
}

/*
 * The distance the sampled height asks a bump-map co-ordinate to move, in that
 * co-ordinate's own UV units: the view direction in the frame the bump map's
 * derivatives give, normalised by its depth so a grazing angle cannot smear the
 * whole map across the surface. Alpha 1 is the outermost point, 0 the innermost;
 * a negative depth reverses that convention.
 */
vec2 bumpOffset(in vec3 p, in mat3 frame, in float height)
{
    /* Parallel projection has no view-space Z term in clip W. */
    vec3 viewDir = projection[2][3] == 0.0 ? vec3(0.0, 0.0, 1.0) : normalize(-p);
    /* The tangent columns are scaled UV gradients, not an orthonormal basis to invert. */
    vec3 vTS = transpose(frame) * viewDir;

    return (vTS.xy / max(vTS.z, 0.1)) * (height * bump_depth);
}

/*
 * The shading normal, from a texel sampled at the displaced co-ordinate and the
 * frame at the unoffset one: single-step parallax, where the frame is not moved
 * with the offset it produces.
 */
vec3 bumpNormal(in mat3 frame, in vec3 sampledNormal)
{
    vec3 sampled = sampledNormal * 2.0 - 1.0;

    /* A zero vector rounds to three RGB8 midpoints, not exact zero. */
    if(!(dot(sampled, sampled) > 4.0 / (255.0 * 255.0)))
        return frame[2];

    sampled.xy *= bump_scale;
    vec3 perturbed = frame * sampled;
    float lengthSquared = dot(perturbed, perturbed);
    return lengthSquared > 0.0 && !isinf(lengthSquared) ? normalize(perturbed) : frame[2];
}

vec4 applyFog(in vec4 inColour, in float dist)
{
    float fog_min = fog_range.x; /* NB: To match softrend, set this to 0. */
    float fog_max = max(fog_range.y + 0.001f, fog_range.y);

    float fog_factor = clamp((fog_max - dist) / (fog_max - fog_min), 0.0, 1.0);
    return mix(fog_colour, inColour, fog_factor);
}

vec2 SurfaceMapEnvironment(in vec3 eye, in vec3 normal, in mat4 model_to_environment) {
    vec3 r;
    float cu, cv;

    /*
     * Generate reflected vector
     */
    r = reflect(eye, normalize(normal));

    /*
     * Rotate vector into the environment frame.
     * This should be the identity matrix if no environment is set.
     */
    vec3 wr2 = normalize(mat3(model_to_environment) * r);

    /*
     * Convert vector to environment coordinates.
     *
     * wr2 is the antipode of softrend's reflected vector
     * (drivers/softrend/mapping.c, SurfaceMapEnvironment), so it adds half a
     * turn to cu and mirrors cv: the +0.5 on cu cancels the half turn, but
     * nothing cancels the mirror, leaving V = 1 - V_softrend. A framebuffer
     * texture is stored bottom-up, so the sampler flips V back and V_softrend
     * comes out; a top-down host upload does not, so it needs V_softrend
     * directly.
     */
    cu = atan(wr2.x, -wr2.z) * 0.159154943091895; /* 1/(2*PI) */
    cv = -wr2.y * 0.5;

    return 0.5 + vec2(cu, environment_bottom_up ? cv : -cv);
}

/*
 * The surface's own co-ordinate, before the surface's map transform: the vertex's,
 * or the one the mapping source generates.
 */
vec2 SurfaceUV(in vec3 position, in vec3 normal, in vec2 uv)
{
    switch(uv_source) {
        case UV_SOURCE_MODEL: {
            /*
             * NB: We need this no-op branch explicitly first because
             * NX Homebrew (Mesa 20.1.0-rc3 + nouveau) is much faster
             * with it here.
             */
            break;
        }

        case UV_SOURCE_ENV_L: {
            /*
             * Generate U,V for environment assuming local eye.
             *
             * softrend/mapping.c - SurfaceMapEnvironmentLocal()
             */
            vec3 eye = normalize(eye_m.xyz - position);
            uv = SurfaceMapEnvironment(eye, normal, environment);
            break;
        }

        case UV_SOURCE_ENV_I: {
            /*
             * Generate U,V for environment assuming infinite eye.
             *
             * softrend/mapping.c - SurfaceMapEnvironmentInfinite()
             */
            vec3 eye = normalize(eye_m.xyz);
            uv = SurfaceMapEnvironment(eye, normal, environment);
            break;
        }

        case UV_SOURCE_GEOMETRY_X: {
            /*
             * Take U,V from vertex Y,Z
             *
             * softrend/mapping.c - SurfaceMapGeometryX()
             */
            uv = position.yz;
            break;
        }

        case UV_SOURCE_GEOMETRY_Y: {
            /*
             * Take U,V from vertex Z,X
             *
             * softrend/mapping.c - SurfaceMapGeometryY()
             */
            uv = position.zx;
            break;
        }

        case UV_SOURCE_GEOMETRY_Z: {
            /*
             * Take U,V from vertex X,Y
             *
             * softrend/mapping.c - SurfaceMapGeometryZ()
             */
            uv = position.xy;
            break;
        }
    }

    return uv;
}

/* The surface's map transform, from its own co-ordinate to the one its maps sample. */
vec2 applyMapTransform(in vec2 uv)
{
    return (mat3(map_transform) * vec3(uv, 1.0)).xy;
}

/* The bump map's modifier, applied before the surface's map transform. */
vec2 applyBumpMapTransform(in vec2 uv)
{
    return (mat3(bump_map_transform) * vec3(uv, 1.0)).xy;
}

/*
 * The surface map's share of an offset measured in the bump map's co-ordinates.
 * bumpUV is mapTransform(bumpMapTransform * surfaceUV) and the colour map is
 * sampled at mapTransform(surfaceUV), so the same distance on the surface reaching
 * the colour map is mapTransform * inverse(bumpMapTransform) * inverse(mapTransform)
 * times the bump offset.
 */
vec2 bumpOffsetToSurfaceUV(in vec2 offset)
{
    mat2 map_linear  = mat2(map_transform);
    mat2 bump_linear = mat2(bump_map_transform);

    return map_linear * inverse(bump_linear) * inverse(map_linear) * offset;
}

void applyBump(in vec3 p, in vec2 surfaceUV, inout vec2 mappedUV, inout vec3 n)
{
    /*
     * Every derivative the bump frame can need is taken here, before any branch,
     * and handed to the constructors: a shadingFrame() fallback chosen on the
     * interpolated w is non-uniform control flow, and a derivative taken inside
     * it is undefined. The UV is the unoffset one, so a sampler picks the level
     * that co-ordinate would have chosen rather than one blurred by the offset.
     */
    vec3 dp1 = dFdx(p);
    vec3 dp2 = dFdy(p);

    vec2 bumpUV  = applyMapTransform(applyBumpMapTransform(surfaceUV));
    vec2 bumpDDX = dFdx(bumpUV);
    vec2 bumpDDY = dFdy(bumpUV);

    if(!bump_enabled)
        return;

    vec3 unitNormal = normalize(n);

    /*
     * The height offset is the one requirement the mapping has to satisfy: its
     * size is measured in the cotangent frame's columns, which carry the
     * mapping's scale, and it is carried back into the colour map's co-ordinates
     * through the inverses of both map transforms. Where the mapping cannot give
     * that frame, or cannot be inverted, the offset is skipped and the shading
     * normal is still perturbed below.
     */
    if(bump_depth != 0.0 && bumpTransformInvertible(mat2(map_transform)) && bumpTransformInvertible(mat2(bump_map_transform))) {
        mat3 frame;

        if(cotangentFrame(dp1, dp2, bumpDDX, bumpDDY, unitNormal, frame)) {
            vec2 offset       = bumpOffset(p, frame, bumpTexel(bumpUV, bumpDDX, bumpDDY).a);
            vec2 mappedOffset = bumpOffsetToSurfaceUV(offset);

            if(!any(isnan(mappedOffset)) && !any(isinf(mappedOffset))) {
                bumpUV += offset;
                mappedUV += mappedOffset;
            }
        }
    }

    /*
     * The shading normal needs a frame, not an invertible mapping: the vertex's
     * own tangent where the model supplied one and the co-ordinate is the model's
     * own, and the mapping's derivative frame everywhere else, so degenerate UVs
     * cost the offset and not the bump.
     */
    if(shading_mode == SHADING_MODE_PHONG && bump_scale != 0.0) {
        mat3 unitFrame;

        if(shadingFrame(unitNormal, tangent, dp1, dp2, bumpDDX, bumpDDY, unitFrame))
            n = bumpNormal(unitFrame, bumpTexel(bumpUV, bumpDDX, bumpDDY).xyz);
    }
}

vec4 getTexColour(in vec2 uv)
{
    switch(texture_mode) {
        case TEXTURE_MODE_NORMAL:
            return texture(main_texture, uv);
        case TEXTURE_MODE_INDEX:
            return texturei(index_texture, main_texture, uv);
        case TEXTURE_MODE_INDEX_FILTER:
            return bilinearFilter(index_texture, main_texture, uv);
        default:
            return vec4(1, 0, 1, 1);
    }
}

void main()
{
    vec2 surfaceUV = SurfaceUV(rawPosition, rawNormal, uv);
    vec2 mappedUV  = applyMapTransform(surfaceUV);

    vec3 shadeNormal = normal;
    applyBump(position.xyz, surfaceUV, mappedUV, shadeNormal);

    vec4 texColour = getTexColour(mappedUV);

    /*
     * The colour key is tested on the raw source texel, before the palette or
     * shade lookup: palette index 0 for an indexed map, black for an RGB one.
     * See resources/aidocs/pixelmap-colour-keying.md.
     */
    bool keyed = (texture_mode == TEXTURE_MODE_NORMAL) ? (texColour.rgb == vec3(0.0, 0.0, 0.0))
                                                       : (texture(index_texture, mappedUV).r == 0u);

    if(!disable_colour_key && keyed)
        discard;

    vec3 lightA = vertexLighting[0];
    vec3 lightD = vertexLighting[1];
    vec3 lightS = vertexLighting[2];

    if(shading_mode == SHADING_MODE_PHONG) {
        accumulateLights(position.xyz, shadeNormal, lightA, lightD, lightS);
    }

    vec4 surfaceColour = colour_source == COLOUR_SOURCE_GEOMETRY ? colour : surface_colour;

    /*
     * If no lighting at all, fullbright baby.
     */
    lightD += (!prelighting && !lighting) ? 1.0 : 0.0;

#if DEBUG_DISABLE_LIGHTS
    lightA = vec3(0);
    lightD = vec3(1);
    lightS = vec3(0);
#endif

    vec4 fragColour = vec4(0);
    fragColour += prelighting ? vec4(colour.rgb, 1) : vec4(0);
    fragColour += ((vec4(lightA + lightD, 1.0)) * (surfaceColour * texColour)) + vec4(lightS, 0.0);

    if(enable_fog) {
        fragColour = applyFog(fragColour, viewDistance);
    }

    fragColour = clamp(fragColour, 0, 1);

    mainColour = fragColour;

    return;
}
