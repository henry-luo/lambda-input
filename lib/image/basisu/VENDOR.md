# Basis Universal transcoder

Upstream [Basis Universal](https://github.com/BinomialLLC/basis_universal), snapshot `v2_50_final_snapshot`, commit `c9891ef68870d5e9e46b4ba73a9d7be960e2a019`.

The `transcoder/` tree, `zstd/zstd.h`, and upstream license and notice files are imported verbatim. The decoder links the Zstandard provider already used by Lambda. The encoder and upstream build system are omitted. `build_native_deps_config.json` builds the transcoder into Lambda's image codec archive (D9.1.5).
