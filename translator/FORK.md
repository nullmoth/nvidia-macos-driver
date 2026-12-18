# Fork note

This translator is a modified copy of metal2vulkan by Anees Iqbal, https://github.com/steelbrain/metal2vulkan,
licensed LGPL-3.0-or-later (see LICENSE and COPYING in this folder). Attribution is kept in `Cargo.toml` (`authors`)
and in the top-level NOTICE.

What changed: the crate is built here as the Metal-to-Vulkan translator of the NullMoth NVIDIA Metal driver, with the
changes that driver needs. The modifications are released under the same licence. The crate is not published
(`publish = false`) and its repository and homepage point at this project, so it does not read as the upstream crate.

The upstream commit this copy started from is not recorded here; add it when it is known.
