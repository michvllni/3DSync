# Security policy

## Supported versions

Only the latest release gets security fixes. The configurator at
https://3dsync.vllni.dev/configurator.html always runs the latest code.

## Reporting a vulnerability

Please report security problems **privately**, not in a public issue:
open the repository's **Security** tab and choose
[**Report a vulnerability**](https://github.com/michvllni/3DSync/security/advisories/new).

Useful to include:

- the 3DSync version (shown on the lower screen) or the configurator page,
- what an attacker needs (for example: on the same Wi-Fi, a crafted
  `3DSync.ini`, a malicious server) and what they gain,
- steps to reproduce; a [debug log](README.md#debug-mode) if it helps —
  passwords and tokens are already removed from it, but user names,
  server addresses, Drive folder IDs and file names are in it.

The maintainer aims to answer within a week. Fixes are released as soon as they
are ready, and the advisory is published with the release that fixes it,
crediting you unless you prefer otherwise.

## Scope

In scope: the 3DS application, the configurator and the Cloudflare Worker
in this repository (including the Google token endpoint
`/api/google/token`).

Out of scope: problems in Dropbox, Google Drive, your own servers, the
3DS system software or custom firmware — report those to their makers.
