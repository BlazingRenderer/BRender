/*
 * A tangent-space bump map for the lit fragment shaders.
 *
 * Fragments only: the derivative frame comes from dFdx/dFdy of the mapping, which a
 * vertex shader does not have, so this is included by the lit fragment shaders and not
 * by render.lighting.glsl, which the vertex stage also includes for its GOURAUD path.
 *
 * glrend's bumpNormal() (drivers/glrend/brender.frag.glsl) is the same construction and
 * the same reasoning: br_vertex carries a tangent, so the shading frame comes from the
 * vertex's own where the group has one, and from the mapping's derivatives - following
 * the interpolated normal on a smoothly shaded triangle - where it has none.
 */
#include "render.lighting.glsl"

layout(location = 8) in vec4 vTangent;

layout(set = 0, binding = 4) uniform sampler2D bump_map;

/*
 * The surface's cotangent frame from the derivatives of the mapping: the frame the height
 * offset is measured in. The frame follows the interpolated normal on a smoothly shaded
 * triangle. Its columns are scaled UV gradients rather than unit vectors - the scale is
 * what the offset is measured in - so the shading normal takes tangentFrame() instead.
 * The derivatives are the caller's, so that every one of them is taken in the shader's
 * uniform control flow.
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

    /*
     * Vulkan's clip space puts y the other way up from GL's, so dFdy runs backwards here and
     * the frame comes out rotated 180 degrees about the normal. Negating the two tangent
     * vectors restores the surface's own handedness: without it this driver samples the
     * parallax offset the other way and reads every map's green channel mirrored.
     */
    frame = mat3(-t * invmax, -b * invmax, n);
    return abs(determinant(frame)) > 0.0;
}

/*
 * The tangent frame from the derivatives of the mapping: the mapping's +U direction
 * projected onto the surface and normalised, and the bitangent that the mapping's +V
 * direction puts on the far side of it. Its columns are unit length and at right angles,
 * because that is the frame a tangent-space normal map is written in - glTF 2.0's tangent
 * is normalised and its bitangent is cross(n, t) * w - whereas cotangentFrame's columns
 * carry the mapping's scale. The two frames are the same frame only where the mapping is
 * conformal; elsewhere the cotangent frame keeps a stretched mapping's tilt, and this one
 * gives the texel the tilt it asks for.
 *
 * dFdy runs backwards under Vulkan's clip space, but dFdx(uv) turns with dFdx(p), so what
 * is recovered here is the surface's own +U and +V directions under either convention and
 * needs no correction the way cotangentFrame's columns do.
 *
 * The mapping is validated here rather than inherited from the offset's gate: the shading
 * normal reaches this frame with degenerate UVs, where the cotangent frame was never
 * built, and the determinant is what the division below needs.
 *
 * The derivatives are the caller's; see cotangentFrame().
 */
bool tangentFrame(in vec3 dp1, in vec3 dp2, in vec2 duv1, in vec2 duv2, in vec3 n, out mat3 frame)
{
    float determinantUV   = determinant(mat2(duv1, duv2));
    float uvLengthSquared = max(dot(duv1, duv1), dot(duv2, duv2));

    /* Perspective interpolation can leave roundoff in an otherwise rank-one UV gradient. */
    if(!(abs(determinantUV) > 1e-4 * uvLengthSquared))
        return false;

    /* The mapping's derivatives: the screen gradients through the inverse of the UV Jacobian. */
    vec3 dPdu = (duv2.y * dp1 - duv1.y * dp2) / determinantUV;
    vec3 dPdv = (duv1.x * dp2 - duv2.x * dp1) / determinantUV;

    vec3  t             = dPdu - n * dot(n, dPdu);
    float lengthSquared = dot(t, t);

    if(!(lengthSquared > 0.0) || isinf(lengthSquared))
        return false;

    t *= inversesqrt(lengthSquared);

    /* The bitangent is whichever side of the tangent the mapping's +V direction falls on. */
    frame = mat3(t, cross(n, t) * sign(dot(cross(n, t), dPdv)), n);
    return true;
}

/*
 * The shading normal's frame: the vertex's own tangent where the model supplied one,
 * and the mapping's derivative frame where it did not. The vertex tangent is the mapping's
 * +U direction under the model's own co-ordinates, so it does not follow the screen-space
 * gradients of a tiled or affine-projected mapping - which is also why a usable vertex
 * frame needs nothing of the mapping here. Returns false only where there is no usable
 * frame at all, so that the normal is left unperturbed there rather than perturbed
 * through an arbitrary frame.
 *
 * The derivatives are the caller's; see cotangentFrame().
 */
bool shadingFrame(in vec3 n, in vec4 vertexTangent, in vec3 dp1, in vec3 dp2, in vec2 duv1, in vec2 duv2, out mat3 frame)
{
    /*
     * w is the bitangent's sign and is interpolated, so a fragment between a usable
     * vertex and an unusable one carries a fraction. abs(w) > 0.5 takes the vertex frame
     * exactly when the interpolation is closer to a usable vertex than to an unusable
     * one; sign() rather than multiplying by w, because a fraction is neither sign.
     */
    if(abs(vertexTangent.w) <= 0.5)
        return tangentFrame(dp1, dp2, duv1, duv2, n, frame);

    /*
     * The interpolated basis is not orthonormal even where every vertex's own is: the
     * tangent and the normal that were perpendicular at the corners are not perpendicular
     * between them, and the component the interpolated tangent carries along the
     * interpolated normal skews the frame, tilting the sampled normal out of the
     * surface's tangent plane. Project the tangent into that plane first, then validate
     * what the projection leaves, then normalise it.
     */
    vec3  t             = vertexTangent.xyz - n * dot(n, vertexTangent.xyz);
    float lengthSquared = dot(t, t);

    if(!(lengthSquared > 0.0) || isinf(lengthSquared))
        return tangentFrame(dp1, dp2, duv1, duv2, n, frame);

    t *= inversesqrt(lengthSquared);

    frame = mat3(t, cross(n, t) * sign(vertexTangent.w), n);
    return true;
}

/*
 * The bump map's texel: .xyz is the tangent-space normal and .a its height. The
 * derivatives belong to the unoffset co-ordinate, so the sampler picks the level that
 * co-ordinate would have chosen rather than one blurred by the offset.
 */
vec4 bumpTexel(in vec2 uv, in vec2 ddx, in vec2 ddy)
{
    return textureGrad(bump_map, uv, ddx, ddy);
}

/*
 * The distance the sampled height asks a bump-map co-ordinate to move, in that
 * co-ordinate's own UV units: the view direction in the frame the bump map's
 * derivatives give, normalised by its depth so a grazing angle cannot smear the whole
 * map across the surface.
 */
vec2 bumpOffset(in vec3 p, in mat3 frame, in float height)
{
    /* Parallel projection has no view-space Z term in clip W. */
    vec3 viewDir = scene.projection[2][3] == 0.0 ? scene.eye_view.xyz : normalize(-p);
    /* The tangent columns are scaled UV gradients, not an orthonormal basis to invert. */
    vec3 vTS = transpose(frame) * viewDir;

    return (vTS.xy / max(vTS.z, 0.1)) * (height * pc.material.bump_depth);
}

/*
 * The shading normal, from a texel sampled at the displaced co-ordinate and the frame at
 * the unoffset one: single-step parallax, where the frame is not moved with the offset it
 * produces.
 */
vec3 bumpNormal(in mat3 frame, in vec3 sampledNormal)
{
    vec3 sampled = sampledNormal * 2.0 - 1.0;

    /* A zero vector rounds to three RGB8 midpoints, not exact zero. */
    if(!(dot(sampled, sampled) > 4.0 / (255.0 * 255.0)))
        return frame[2];

    sampled.xy *= pc.material.bump_scale;
    vec3 perturbed = frame * sampled;
    float lengthSquared = dot(perturbed, perturbed);
    return lengthSquared > 0.0 && !isinf(lengthSquared) ? normalize(perturbed) : frame[2];
}

bool bumpTransformInvertible(mat2 transform)
{
    float det = abs(determinant(transform));
    float normSquared = dot(transform[0], transform[0]) + dot(transform[1], transform[1]);

    /* inverse() may reciprocate the determinant before multiplying the adjugate. */
    return det >= 1.17549435e-38 && !isinf(det) && det > 1e-4 * normSquared;
}

void applyBump(in vec3 p, in vec2 surfaceUV, inout vec2 mappedUV, inout vec3 n)
{
    /*
     * Every derivative the bump frame can need is taken here, before any branch, and
     * handed to the constructors: a shadingFrame() fallback chosen on the interpolated w
     * is non-uniform control flow, and a derivative taken inside it is undefined. The UV
     * is the unoffset one, so a sampler picks the level that co-ordinate would have chosen
     * rather than one blurred by the offset.
     */
    vec3 dp1 = dFdx(p);
    vec3 dp2 = dFdy(p);

    vec2 bumpUV  = applyMapTransform(applyBumpMapTransform(surfaceUV));
    vec2 bumpDDX = dFdx(bumpUV);
    vec2 bumpDDY = dFdy(bumpUV);

    if(pc.material.bump_enabled == 0u)
        return;

    vec3 unitNormal = normalize(n);
    vec4 bumpLinear = bumpMapLinear();

    /*
     * The height offset is the one requirement the mapping has to satisfy: its size is
     * measured in the cotangent frame's columns, which carry the mapping's scale, and it
     * is carried back into the colour map's co-ordinates through the inverses of both map
     * transforms. Where the mapping cannot give that frame, or cannot be inverted, the
     * offset is skipped and the shading normal is still perturbed below.
     */
    if(pc.material.bump_depth != 0.0 && bumpTransformInvertible(mat2(pc.map_linear.xy, pc.map_linear.zw)) &&
       bumpTransformInvertible(mat2(bumpLinear.xy, bumpLinear.zw))) {
        /*
         * Only the offset keeps the derivative frame: its columns are scaled UV
         * gradients, which is the unit the offset is measured in. A unit-length vertex
         * tangent does not carry that scale, so it is the shading normal's frame alone.
         */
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
     * The shading normal needs a frame, not an invertible mapping: the vertex's own
     * tangent where the model supplied one, and the mapping's derivative frame only where
     * it did not, so degenerate UVs cost the offset and not the bump.
     */
    if(!gouraudShading() && pc.material.bump_scale != 0.0) {
        mat3 unitFrame;

        if(shadingFrame(unitNormal, vTangent, dp1, dp2, bumpDDX, bumpDDY, unitFrame))
            n = bumpNormal(unitFrame, bumpTexel(bumpUV, bumpDDX, bumpDDY).xyz);
    }
}
