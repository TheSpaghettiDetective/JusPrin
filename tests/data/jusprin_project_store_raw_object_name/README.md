# A project saved with a raw object file name

One local project, a 20 mm box named `Exaltação: 24.11.2026`, saved on macOS
by a build of JusPrin 2.1.2's code (jusprin-dev `ebdd0a5fd5`), copied from
`<data dir>/jusprin/projects/` without the runtime folders (`lock`,
`pending`, `materialized`).

Until that build, OrcaSlicer's 3MF writer named an object's own file inside a
project after the object's name as it was, so this project's manifest,
`metadata.3mf` and stored object file all say
`3D/Objects/Exaltação: 24.11.2026_1.model`. The writer now replaces the
characters a file name cannot hold (`< > : / \ | ? * "`) with `_`
(`object_model_file_name` in `src/libslic3r/Format/bbs_3mf.cpp`). Projects
saved before that keep the raw name in their files and must still open, and
their later versions, which reuse the stored object file under the cleaned
name, must still restore.

`verify_project_saved_with_raw_object_file_name` in
`tests/workspace/real_adapter_harness.cpp` checks both. It is skipped on
Windows, which refuses a colon in a file name: no Windows build could save
such a project, and one copied there does not open.

Do not change the saved files.
