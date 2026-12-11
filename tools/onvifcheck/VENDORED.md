# onvifcheck (vendored)

- Source: https://github.com/andylee77/onvifcheck
- Commit: 2f4a8b505e88b9c5b25ab9f59d76c7f9c8cdf087
- Version: v0.1.2 (2026-12-11)
- License: MIT (see `LICENSE`)

This is the upstream tree copied verbatim, minus `.git`, so CI does not depend
on an external repository. The `onvifcheck` workflow runs it from here.

## Updating

Copy the new upstream tree over this directory (keep `VENDORED.md`) and bump
`ONVIFCHECK_VERSION` in `.github/workflows/onvifcheck.yml`. The version is part
of the cache key, so the dependency and schema caches are rebuilt when the
vendored copy changes.
