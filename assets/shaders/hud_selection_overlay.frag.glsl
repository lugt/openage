#version 330

in vec2 shape_position;
uniform vec4 health_color;
uniform float health_fraction;
uniform bool overlay_bar;
uniform bool is_building;
uniform int overlay_kind;
uniform float marker_progress;

layout(location=0) out vec4 out_col;

void main() {
    if (overlay_bar) {
        if (abs(shape_position.x) > 0.93 || abs(shape_position.y) > 0.68) {
            out_col = vec4(0.05, 0.05, 0.06, 1.0);
        }
        else {
            float fill_x = (shape_position.x + 0.93) / 1.86;
            vec4 fill_col = vec4(0.16, 0.86, 0.22, 1.0);
            vec4 empty_col = vec4(0.68, 0.14, 0.14, 1.0);
            out_col = fill_x <= health_fraction ? fill_col : empty_col;
        }
    }
    else if (overlay_kind == 1) {
        // Semi-transparent 3x3 farm placement preview with furrowed soil/crop pattern.
        vec2 fw = max(fwidth(shape_position), vec2(0.005));
        vec2 edge_dist = (1.0 - abs(shape_position)) / fw;
        float border = 1.0 - smoothstep(1.8, 3.0, min(edge_dist.x, edge_dist.y));
        float stripe = 0.5 + 0.5 * sin(shape_position.x * 26.0);
        vec3 soil = vec3(0.42, 0.29, 0.17);
        vec3 crop = vec3(0.32, 0.56, 0.22);
        vec3 base = mix(soil, crop, stripe) * health_color.rgb;
        vec3 col = mix(base, vec3(0.85, 0.95, 0.75) * health_color.rgb, border);
        out_col = vec4(col, mix(0.55, 0.88, border));
    }
    else if (overlay_kind == 2) {
        // Animated contracting ring + X ground marker for right-click move / rally point.
        float scale = mix(1.0, 0.22, clamp(marker_progress, 0.0, 1.0));
        vec2 p = shape_position / scale;
        float r = length(p);
        float ring = smoothstep(0.66, 0.74, r) * (1.0 - smoothstep(0.86, 0.94, r));
        float cross_dist = min(abs(p.x - p.y), abs(p.x + p.y));
        float cross = (1.0 - smoothstep(0.08, 0.18, cross_dist)) * (1.0 - smoothstep(0.62, 0.72, r));
        float coverage = clamp(max(ring, cross), 0.0, 1.0);
        if (coverage <= 0.0) {
            discard;
        }
        float alpha = coverage * (1.0 - clamp(marker_progress, 0.0, 1.0)) * 0.95;
        out_col = vec4(health_color.rgb, alpha);
    }
    else if (overlay_kind == 3) {
        // Persistent rally point diamond + inner dot for selected production building.
        float d = abs(shape_position.x) + abs(shape_position.y);
        float diamond = smoothstep(0.62, 0.70, d) * (1.0 - smoothstep(0.84, 0.92, d));
        float dot_c = 1.0 - smoothstep(0.22, 0.30, length(shape_position));
        float coverage = clamp(max(diamond, dot_c), 0.0, 1.0);
        if (coverage <= 0.0) {
            discard;
        }
        out_col = vec4(health_color.rgb, coverage * 0.9);
    }
    else if (is_building) {
        vec2 fw = max(fwidth(shape_position), vec2(0.005));
        vec2 edge_dist = (1.0 - abs(shape_position)) / fw;
        float dist_px = min(edge_dist.x, edge_dist.y);
        float coverage = 1.0 - smoothstep(1.8, 2.8, dist_px);
        if (coverage <= 0.0) {
            discard;
        }
        out_col = vec4(1.0, 1.0, 1.0, coverage);
    }
    else {
        float radius = length(shape_position);
        float edge = max(fwidth(radius), 0.01);
        float coverage = smoothstep(0.83 - edge, 0.83 + edge, radius) *
                         (1.0 - smoothstep(0.97 - edge, 0.97 + edge, radius));
        if (coverage <= 0.0) {
            discard;
        }
        out_col = vec4(1.0, 1.0, 1.0, coverage);
    }
}
