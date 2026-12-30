
vec4 textureCond(sampler2D layerSampler, uint layerIdx, vec2 pos, bool unnormalized) {
    vec2 texSize = textureSize(layerSampler, 0);
    vec2 coord = pos;
#ifndef BLUR_DONT_SCALE
    coord = ((coord + u_offset[layerIdx]) * u_scale[layerIdx]);

    if (coord.x < 0.0f       || coord.y < 0.0f ||
        coord.x >= texSize.x || coord.y >= texSize.y) {
        float border = (u_borderMask & (1u << layerIdx)) != 0 ? 1.0f : 0.0f;
        return vec4(0.0f, 0.0f, 0.0f, border);
    }
#endif

    if (!unnormalized)
        pos /= texSize;

    return textureLod(layerSampler, coord, 0.0f);
}

vec4 gaussian_blur(sampler2D layerSampler, uint layerIdx, vec2 pos, bool vertical, bool unnormalized) {
    vec4 color = vec4(0);

    uint colorspace = get_layer_colorspace(layerIdx);

    for (int i = 0; i < u_blur_steps; i++) {
        vec2 posOffset = vertical ? vec2(0.0f, u_blur_offsets[i]) : vec2(u_blur_offsets[i], 0.0f);
        float weight = u_blur_weights[i];

        vec4 tmp0 = textureCond(layerSampler, layerIdx, pos - posOffset, unnormalized);
        tmp0.rgb = colorspace_plane_degamma_tf(tmp0.rgb, colorspace) * weight;
        color += tmp0;

        vec4 tmp1 = textureCond(layerSampler, layerIdx, pos + posOffset, unnormalized);
        tmp1.rgb = colorspace_plane_degamma_tf(tmp1.rgb, colorspace) * weight;
        color += tmp1;
    }

    if (vertical)
    {
        color.rgb = apply_layer_color_mgmt(color.rgb, layerIdx, colorspace);
    }

    return color;
}
