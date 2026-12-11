# onvifcheck (vendored)

- Source: https://github.com/thingino/onvifcheck
- Commit: fc407f573d9d4a576d5f3d6f7d6b4fbef2692e72
- Version: v0.2.0 (2026-12-11)
- License: MIT (see `LICENSE`)

This is the upstream tree copied verbatim, minus `.git`, so CI does not depend
on an external repository. The `onvifcheck` workflow runs it from here.

## Updating

Copy the new upstream tree over this directory (keep `VENDORED.md`) and bump
`ONVIFCHECK_VERSION` in `.github/workflows/onvifcheck.yml`. The version is part
of the cache key, so the dependency and schema caches are rebuilt when the
vendored copy changes.
