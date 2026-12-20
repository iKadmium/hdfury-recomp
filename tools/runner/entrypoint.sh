#!/usr/bin/env bash
# The release runner's entrypoint (the Dockerfile's runner stage;
# tools/runner/README.md). Registers a self-hosted GitHub Actions runner for
# one job (ephemeral), runs it, and exits; the container's restart policy
# starts it again for the next job.
#
# RUNNER_PAT is a fine-grained token for this repository only, with
# Administration read/write: the permission GitHub requires to create runner
# registration tokens. Starting as root, the entrypoint swaps it for a
# registration token (valid an hour) and starts again as the unprivileged
# runner user without it: the process that runs the jobs never has it in
# its environment (/proc/1/environ is that process's), and with no Docker
# socket in the container a job cannot ask Docker either.
#
# Environment:
#   GITHUB_REPOSITORY  owner/repo (required)
#   RUNNER_PAT         the token above (required; removed before any job)
#   RUNNER_NAME        default hdfury-release-<hostname>
#   RUNNER_LABELS      default hdfury-release; the only labels it has (no
#                      self-hosted/Linux/X64), so only workflows asking for
#                      exactly these get it
set -euo pipefail
: "${GITHUB_REPOSITORY:?set GITHUB_REPOSITORY=owner/repo}"
NAME="${RUNNER_NAME:-hdfury-release-$(hostname)}"
LABELS="${RUNNER_LABELS:-hdfury-release}"
RUNNER_HOME=/opt/actions-runner

if [ "$(id -u)" = 0 ]; then
    : "${RUNNER_PAT:?set RUNNER_PAT (tools/runner/README.md)}"
    # The MSVC CRT/Windows SDK and the Android SDK/NDK, which the published
    # image may not contain: into the licensed volume, the first time and
    # whenever the pins change (15-30 min; otherwise a moment).
    hdfury-install-licensed /opt/licensed
    token=$(GH_TOKEN="$RUNNER_PAT" gh api -X POST "repos/$GITHUB_REPOSITORY/actions/runners/registration-token" --jq .token)
    [ -n "$token" ] || { echo "[runner] GitHub gave no registration token" >&2; exit 1; }
    # The volumes Docker created belong to root the first time: the builds write them.
    for d in /work /ccache; do
        [ -d "$d" ] && chown runner:runner "$d"
    done
    # Again as the runner user, with the image's environment (the toolchain's
    # PATH and the like) and the short-lived registration token. The long-
    # lived token is dropped here.
    exec setpriv --reuid=runner --regid=runner --init-groups \
        env -u RUNNER_PAT -u GH_TOKEN HOME=/home/runner USER=runner RUNNER_NAME="$NAME" RUNNER_LABELS="$LABELS" REG_TOKEN="$token" \
            "$0"
fi

cd "$RUNNER_HOME"
# An earlier registration (an ephemeral runner removes itself after its job;
# one that was stopped mid-job leaves these behind).
rm -f .runner .credentials .credentials_rsaparams
./config.sh --unattended --ephemeral --replace \
    --url "https://github.com/$GITHUB_REPOSITORY" --token "$REG_TOKEN" \
    --name "$NAME" --labels "$LABELS" --no-default-labels --work /work
unset REG_TOKEN
exec ./run.sh
