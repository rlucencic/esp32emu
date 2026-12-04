# esp32emu roadmap

Proposed work in priority order. See [Using it](README.md#using-it) and the [web API](README.md#web-api) for the current project.

1. **Add a shared runtime build matrix.** Document a reproducible job that
   checks out sibling projects at explicit revisions, builds both board targets
   with representative machine configs and runs the ROM-free host tests. Start
   with the shared presenter checks and one machine build per target.
