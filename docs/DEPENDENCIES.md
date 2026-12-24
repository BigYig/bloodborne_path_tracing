# Bundled source dependencies

This snapshot includes the source used by the build. The revisions below come from the Windows 1.9.9 release of bbport. Each dependency retains its own license.

| Directory | Upstream revision |
| --- | --- |
| `gpu/third_party/fsr-vulkan` | [`c64f093404125e960813f95f1996c14780f0dd69`](https://github.com/FireBurn/FSR-Vulkan/tree/c64f093404125e960813f95f1996c14780f0dd69) |
| `gpu/third_party/imgui` | [`f1cc2ae15e53a861a874c3034aae6798fde194ab`](https://github.com/ocornut/imgui/tree/f1cc2ae15e53a861a874c3034aae6798fde194ab) |
| `third_party/LibAtrac9` | [`efca2e3af35562a09a9bb6deed90e45b4b824dc4`](https://github.com/Thealexbarney/LibAtrac9/tree/efca2e3af35562a09a9bb6deed90e45b4b824dc4) |
| `gpu/third_party/magic_enum` | [`e046b69a3736d314fad813e159b1c192eaef92cd`](https://github.com/Neargye/magic_enum/tree/e046b69a3736d314fad813e159b1c192eaef92cd) |
| `gpu/third_party/miniz` | [`2948eebafc5b9f1c69bebed80333e403a09bd62d`](https://github.com/richgel999/miniz/tree/2948eebafc5b9f1c69bebed80333e403a09bd62d) |
| `gpu/third_party/xbyak` | [`cd6bad3cad2e07a3e277c23d2b1f065320024717`](https://github.com/herumi/xbyak/tree/cd6bad3cad2e07a3e277c23d2b1f065320024717) |

The FSR-Vulkan tree includes the three patches from [bbport 1.9.9](https://github.com/Supermedo/bloodborne_pc/tree/windows-v1.9.9/gpu/patches/fsr-vulkan). They add FSR 4 profiling by deadinside, include the mutex header for libc++ and release frame generation allocations. These edits are already applied.
