#version 330 core
layout(location = 0) in vec3 a_position;
layout(location = 1) in vec3 a_normal;
layout(location = 2) in vec4 a_color0;
layout(location = 3) in vec2 a_texcoord0;
uniform mat4 u_projection;
uniform mat4 u_modelview;
uniform mat3 u_normal_mtx;
uniform vec4 u_texmtx_row0[2];
uniform vec4 u_texmtx_row1[2];
uniform int u_texmtx_enable[2];
uniform int u_texgen_src[2];  /* 1=GX_TG_NRM, 4=GX_TG_TEX0, etc. */
out vec4 v_color;
out vec2 v_texcoord0;
out vec2 v_texcoord1;
out vec3 v_normal;
out float v_fog_z;
#ifdef AC_VERTEX_LIGHTING
/* GX color channel 0 lit per vertex, as the GameCube does it: the same model as default.frag's
   per-pixel path, which this replaces when defined (Switch: switch_glue.c) */
uniform ivec4 u_lighting_cfg0; /* x=lighting, y=mat_src, z=amb_src, w=num_chans */
uniform ivec4 u_lighting_cfg1; /* x=alpha_lighting, y=alpha_mat_src, z=light_mask */
uniform vec4 u_chan_color[2];  /* 0=mat, 1=amb */
uniform vec3 u_light_pos[8];
uniform vec4 u_light_color[8];
out vec4 v_lit;
#endif
void main() {
    vec4 eyePos = u_modelview * vec4(a_position, 1.0);
    gl_Position = u_projection * eyePos;
    v_fog_z = -eyePos.z;
    v_color = a_color0;
    v_normal = normalize(u_normal_mtx * a_normal);
#ifdef AC_VERTEX_LIGHTING
    {
        vec3 matC = (u_lighting_cfg0.y != 0) ? a_color0.rgb : u_chan_color[0].rgb;
        vec3 ambC = (u_lighting_cfg0.z != 0) ? a_color0.rgb : u_chan_color[1].rgb;
        if (u_lighting_cfg0.x != 0) {
            vec3 lightAccum = ambC;
            for (int i = 0; i < 8; i++) {
                if ((u_lighting_cfg1.z & (1 << i)) != 0) {
                    vec3 L = normalize(u_light_pos[i]);
                    lightAccum += clamp(dot(v_normal, L), 0.0, 1.0) * u_light_color[i].rgb;
                }
            }
            v_lit.rgb = matC * clamp(lightAccum, 0.0, 1.0);
        } else {
            v_lit.rgb = matC;
        }
        float matA = (u_lighting_cfg1.y != 0) ? a_color0.a : u_chan_color[0].a;
        v_lit.a = (u_lighting_cfg1.x != 0) ? matA * u_chan_color[1].a : matA;
    }
#endif
    vec4 tc0 = (u_texgen_src[0] == 1) ? vec4(v_normal, 1.0) : vec4(a_texcoord0, 0.0, 1.0);
    if (u_texmtx_enable[0] != 0) {
        v_texcoord0 = vec2(dot(u_texmtx_row0[0], tc0), dot(u_texmtx_row1[0], tc0));
    } else {
        v_texcoord0 = tc0.xy;
    }
    vec4 tc1 = (u_texgen_src[1] == 1) ? vec4(v_normal, 1.0) : vec4(a_texcoord0, 0.0, 1.0);
    if (u_texmtx_enable[1] != 0) {
        v_texcoord1 = vec2(dot(u_texmtx_row0[1], tc1), dot(u_texmtx_row1[1], tc1));
    } else {
        v_texcoord1 = tc1.xy;
    }
}
