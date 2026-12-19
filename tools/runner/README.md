# The release runner

Publishing a release on GitHub builds its packages on the build machine and
attaches them: `.github/workflows/release.yml` runs on a self-hosted GitHub
Actions runner in a container (the Dockerfile's `runner` stage), started
there with Docker Compose. Nothing else is needed on the machine: no SSH, no
clone, no Git Bash.

## Releasing

1. On GitHub, draft a new release: a new tag (`v0.2.1`) on `main`, title and
   notes, **Set as a pre-release**, Publish.
2. The workflow builds the Windows zip, both AppImages and the signed APK
   (30-60 min, less when little changed), attaches them with `SHA256SUMS`,
   and clears the pre-release flag.

The build machine must be awake with the runner up; a job waits up to 24 h
for it. To rebuild a release's packages: Actions -> release -> Run workflow,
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
4. In a checkout of this repository: copy `tools/runner/.env.example` to
   `tools/runner/.env` (git-ignored) and fill it in.
5. `cd tools/runner && docker compose up -d --build`

`docker compose logs -f` shows it register ("Listening for Jobs"); the
repository's Settings -> Actions -> Runners lists it as `hdfury-release`.
After updating the checkout, `docker compose up -d --build` again.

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

`work` holds the checkout with its build trees (`build/<preset>`) and the
02.51 update `hdfury-setup` downloads (`data/`), so a release rebuilds only
what changed; `ccache` the compiler cache. `docker compose down -v` throws
them away (the next release then builds everything, an hour or more).
