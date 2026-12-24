# Parallel GPU command processing

Draw preparation can run on worker threads. The two-stage draw pipeline separates command recording from draw preparation while preserving submission order.

See the [upstream technical reference](https://github.com/Supermedo/bloodborne_pc/blob/windows-v1.9.9/docs/parallel_gpu.md) for the original implementation.
