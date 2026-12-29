// SPDX-License-Identifier: GPL-2.0-or-later

const float MinLobeProbability = 1.0 / 64.0;
// Checkerboard tracing doubles the reciprocal probability weight.
const float MaxLobeWeight = 2.0 / MinLobeProbability;

float RoughnessReflectionChance(float reflected, float matte, float alpha) {
    if (reflected == 0.0) {
        return 0.0;
    }
    if (matte == 0.0) {
        return 1.0;
    }

    // Sample sharper reflections more often and bound reciprocal weights for mixed lobes.
    const float roughness = sqrt(max(alpha, 0.0));
    const float boost = 1.0 + 3.0 * (1.0 - smoothstep(0.0, 0.45, roughness));
    const float odds = (reflected / matte) * boost;
    const float probability = 1.0 - 1.0 / (1.0 + odds);
    return clamp(probability, MinLobeProbability, 1.0 - MinLobeProbability);
}
