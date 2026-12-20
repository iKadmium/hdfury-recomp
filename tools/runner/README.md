# The release runner

Publishing a release on GitHub builds its packages on the build machine and
attaches them: `.github/workflows/release.yml` runs on a self-hosted GitHub
Actions runner in a container. The machine needs only Docker and two files:
no clone, no SSH, nothing to keep in step with the source.

- **The image** (`ghcr.io/ikadmium/hdfury-runner`) is the Dockerfile's
  `runner` stage, published by `.github/workflows/runner-image.yml` whenever
  what goes into it changes on `main` (the toolchain, not the game: every
  job checks the release's source out fresh). To take up a new image:
  `docker compose pull && docker compose up -d`.
- **What the image may not contain** -- the MSVC CRT and Windows SDK (xwin)
  and the Android SDK/NDK, whose licences do not allow redistribution -- is
  installed on the machine at the runner's first start, into a volume
  (`tools/toolchain/install-licensed.sh`; 15-30 min), and again only when
  its pins change. The dev image builds the same parts locally.

## Releasing

1. On GitHub, draft a new release: a new tag (`v0.2.1`) on `main`, title and
   notes, **Set as a pre-release**, Publish.
2. The workflow builds the Windows zip, both AppImages and the signed APK
   (30-60 min, less when little changed), attaches them with `SHA256SUMS`,
   and clears the pre-release flag.

The machine must be awake with the runner up; a job waits up to 24 h for
it. To rebuild a release's packages: Actions -> release -> Run workflow,
with its tag.

## Setting up the build machine (once)

1. Docker (Docker Desktop on Windows, started at login).
2. The Android release key in a folder of its own, e.g. `~/.hdfury`:
   `android-release.jks` and `android-release.env`
   (`tools/android/make-release-key.sh`).
3. A token for registering the runner: GitHub -> Settings -> Developer
   settings -> Fine-grained tokens -> Generate. Repository access: only
   `hdfury-recomp`. Repository permissions: **Administration: Read and
   write**, nothing else. Give it an expiry and renew it.
4. A folder with `compose.yml` and `.env.example` from this directory; copy
   `.env.example` to `.env` there and fill it in.
5. `docker compose up -d`

Over SSH on Windows, Docker's credential helper fails ("A specified logon
session does not exist"), even for public images: Docker picks Windows'
credential manager by default. Give the session a config of its own with
any `auths` entry, which keeps Docker from choosing a helper:
`{"auths": {"placeholder.invalid": {}}}` in a folder, then
`DOCKER_CONFIG=<that folder, as a Windows path> docker compose pull`.

`docker compose logs -f runner` shows the first start install the licensed
parts, then register ("Listening for Jobs"); the repository's Settings ->
Actions -> Runners lists it as `hdfury-release`.

The image package is public (it holds nothing we may not redistribute). If
it is ever made private, the machine needs `docker login ghcr.io` with a
classic token that has `read:packages`.

## How it is locked down

- The workflow runs only for releases the repository owner made and runs the
  owner started (by account id), and only on this runner.
- The runner has a single label, `hdfury-release`, and none of GitHub's
  defaults (`self-hosted`, `Linux`, `X64`), so only a job asking for exactly
  that label gets it.
- Fork pull requests need the owner's approval before any workflow runs
  (Settings -> Actions -> General). Never approve one that changes
  `.github/workflows`.
- It is ephemeral (one job, then it registers again), runs jobs as an
  unprivileged user, and has no Docker socket.
- The registration token is used once at start, as root, and is not in the
  environment of anything that runs a job. The Android key is mounted
  read-only and never leaves the machine (not in GitHub secrets).
- `v*` tags can only be created, moved or deleted by the owner (a tag
  ruleset).

## Volumes

`licensed` holds the installed SDKs; `work` the checkout with its build
trees (`build/<preset>`) and the 02.51 update `hdfury-setup` downloads
(`data/`), so a release rebuilds only what changed; `ccache` the compiler
cache. `docker compose down -v` throws them away (the next start installs
the SDKs again, and the next release builds everything, an hour or more).

## Developing it

`docker build --target runner -f .devcontainer/Dockerfile -t hdfury/runner .`
builds the image locally; point `compose.yml`'s `image:` at it to try it.
