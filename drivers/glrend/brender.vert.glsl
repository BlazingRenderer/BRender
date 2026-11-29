#version 430 core

#include "brender.common.glsl"

layout(location=0) in vec3 aPosition;
layout(location=1) in vec2 aUV;
layout(location=2) in vec3 aNormal;
layout(location=3) in vec4 aColour;
layout(location=4) in vec4 aTangent;

layout(location=0) out vec4 position;
layout(location=1) out vec3 normal;
layout(location=2) out vec2 uv;
layout(location=3) out vec4 colour;

/*
 * [0] = Ambient
 * [1] = Diffuse
 * [2] = Specular
 */
layout(location=4) out mat3 vertexLighting;

layout(location=7) out vec3 rawPosition;
layout(location=8) out vec3 rawNormal;

layout(location=9) out float viewDistance;

layout(location=10) out vec4 tangent;

out float gl_ClipDistance[MAX_CLIP_PLANES];

void main()
{
    vec4 pos = vec4(aPosition, 1.0);

    position = model_view * pos;
    normal = normalize(mat3(normal_matrix) * aNormal);
    uv = aUV;
    colour = aColour;

    viewDistance = -position.z;

    vertexLighting = mat3(0);

    if(shading_mode == SHADING_MODE_GOURAUD) {
        accumulateLights(position.xyz, normal, vertexLighting[0], vertexLighting[1], vertexLighting[2]);
    }

    rawPosition = aPosition;
    rawNormal   = aNormal;

    /*
     * The tangent frame is built where the fragment shader has it: position is
     * model_view * pos, so the tangent is a direction in view space. It takes
     * model_view, not the normal matrix: a tangent lies *in* the surface and
     * transforms with it, where the normal matrix exists to keep a normal
     * perpendicular under a non-uniform scale, and would tilt the frame off the
     * tangent plane. A vertex with no usable tangent - w == 0, or a zero
     * direction - contributes zero, so the fragment shader falls back rather
     * than normalising it.
     *
     * w is the bitangent's sign, and it carries the model transform's handedness
     * with it: cross(A*N, A*T) is determinant(A) times the image of
     * cross(N, T), so under a mirror (a negative determinant, as a negative
     * scale gives) cross(N', T') is the *negative* of the bitangent's image and a
     * w carried unchanged would reconstruct it on the wrong side. sign() is 0
     * for a singular transform: the surface has collapsed, so no frame survives
     * and the vertex contributes no tangent - the same fallback state as w == 0,
     * and no NaN either way.
     */
    vec3  tangentDirection     = mat3(model_view) * aTangent.xyz;
    float tangentLengthSquared = dot(tangentDirection, tangentDirection);
    float handedness           = sign(determinant(mat3(model_view)));

    tangent = aTangent.w != 0.0 && handedness != 0.0 && tangentLengthSquared > 0.0
                  ? vec4(tangentDirection * inversesqrt(tangentLengthSquared), aTangent.w * handedness)
                  : vec4(0.0);

    pos = mvp * pos;

    gl_Position = pos;

    /*
     * Switched from "num_clip_planes" to "MAX_CLIP_PLANES" so it will be unrolled.
     */
    for(int i = 0; i < MAX_CLIP_PLANES; ++i) {
        gl_ClipDistance[i] = dot(position, clip_planes[i]);
    }
}
