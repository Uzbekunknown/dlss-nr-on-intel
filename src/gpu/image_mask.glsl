/* image_mask.glsl - the layer's interface mask on the GPU image path, for image_stats.comp's
 * count (mode 6) and image_compose.comp's restore (MASK), so that both read it one way.
 *
 * The buffer: four words of header, the first the count of held pixels image_stats.comp adds
 * up (zero when the host fills the buffer), then the mask as the layer sent it, a byte a pixel
 * at the frame's extent, marked above 127. A pixel is held as `nr_daemon.solid_regions` holds
 * it: at least three quarters of the 7x7 window around it marked (SOLID_RADIUS 3, majority
 * 0.75), what lies past the frame's edge counting as unmarked. In integers, 4 * marked >= 147,
 * where solid_regions compares the count with 0.75 * 49 in double. */
layout(buffer_reference, scalar, buffer_reference_align = 4) buffer MaskWords { uint v[]; };

bool interface_marked(uint64_t mask, uint index) {
    uint word = MaskWords(mask).v[4u + (index >> 2u)];
    return ((word >> ((index & 3u) * 8u)) & 255u) > 127u;
}

bool interface_held(uint64_t mask, uint frame_width, uint frame_height, uint x, uint y) {
    uint marked = 0u;
    for (int dy = -3; dy <= 3; ++dy) {
        int row = int(y) + dy;
        if (row < 0 || row >= int(frame_height)) continue;
        for (int dx = -3; dx <= 3; ++dx) {
            int column = int(x) + dx;
            if (column < 0 || column >= int(frame_width)) continue;
            if (interface_marked(mask, uint(row) * frame_width + uint(column))) marked++;
        }
    }
    return 4u * marked >= 147u;
}

/* A ten-bit channel's value / 1023 to the float32 NumPy's division gives, without a division,
 * which Vulkan lets be a ulp off: value / 1023's binary expansion is value's ten bits repeated,
 * so the significand is the 24 bits after the leading one and the next bit rounds it (no tie,
 * the expansion never ends). Checked on all 1024 values against np.float32(v) / 1023. */
float decoded_ten(uint value) {
    if (value == 0u) return 0.0;
    uint highest = uint(findMSB(value));
    uint64_t repeated = (uint64_t(value) << 30u) | (uint64_t(value) << 20u) |
                        (uint64_t(value) << 10u) | uint64_t(value);
    uint mantissa = uint(repeated >> (7u + highest)) + uint((repeated >> (6u + highest)) & 1ul);
    return uintBitsToFloat(((highest + 117u) << 23u) + (mantissa - 0x800000u));
}
