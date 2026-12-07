# Running on a Mullion build with BetterXen's fixes

BetterXen needs two Mullion fixes that are not yet merged upstream. Until they are, install the patched build below into the bottle you run with. This page replaces the pinned notice #854.

| Upstream pull request | What it fixes | Effect without it |
| --- | --- | --- |
| [dttdrv/mullion#438](https://github.com/dttdrv/mullion/pull/438) | An aliasing barrier makes memory written through one buffer over imported (title) memory visible through another buffer over the same pages. | With unified title memory (ADR 0011), GPU work that writes title memory through one placed buffer and reads it through another reads stale data; stale indirect arguments can stall the GPU (#824). The shim records the barriers the title does not (#842). |
| [dttdrv/mullion#439](https://github.com/dttdrv/mullion/pull/439) | Reserved (tiled) textures only in formats Mullion can tile; the sparse tile-size query is asked with the real Metal format. | The driver's tile-size query divides by zero (exit status 148). BetterXen avoids those formats on its side as well (#858). |

## Install

A prebuilt archive from the fork's CI is at <https://github.com/atesahmet0/mullion/releases/tag/imported-aliases-068aab27> (SHA-256 `1191787cfe52c5c05b0cf3c18e632557da550e6230c51fca6049ddbf96343191`). It contains #438; a build with #439 as well is produced the same way from the fork's branches.

Mullion's installer keeps a bottle's libraries in `~/Library/Mullion/Bottles/<bottle>/lib/dxmt/`. With nothing running in the bottle, and holding the GPU lock (`scripts/gpu-lock.sh`) so no test runs during the swap:

```sh
B=~/Library/Mullion/Bottles/<bottle>/lib/dxmt
cp -pR "$B" "$B.before-patched"                    # backup
tar xzf mullion-imported-aliases-068aab27.tar.gz
for d in x86_64-windows x86_64-unix i386-windows; do cp mullion-imported-aliases/$d/* "$B/$d/"; done
```

To go back: `rm -rf "$B" && mv "$B.before-patched" "$B"`.

## Check

- `BX_TEST_ALIAS_VISIBLE=1` makes `test_d3d12_alias_barrier` and `test_d3d12_unified_indirect` (case 3, #839) also check the values read. They pass only with #438 installed.
- `test_d3d12_lazy_texture_formats` passes on both the stock and the patched build, because the shim avoids the formats. The Mullion test for #439 is `d3d12_tiled_formats`.

When both pull requests are merged and released upstream, reinstall Mullion normally and delete this page.
