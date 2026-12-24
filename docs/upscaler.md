# Temporal upscaling

Camera motion comes from scene transforms. Object motion accounts for moving geometry. The temporal upscaler uses these vectors with depth, jitter and the rendered image to reconstruct the output.

See the [upstream technical reference](https://github.com/Supermedo/bloodborne_pc/blob/windows-v1.9.9/docs/upscaler.md) for the original implementation.
