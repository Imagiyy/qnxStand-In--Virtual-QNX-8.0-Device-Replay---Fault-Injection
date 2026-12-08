#!/bin/sh
# SPDX-License-Identifier: MIT
# scripts/watch_deploy.sh - Host-side poll/build/deploy/verify loop for QNX target.
set -eu

QNX_IP="${QNX_IP:-}"
QNX_USER="${QNX_USER:-root}"
QNX_PORT="${QNX_PORT:-22}"
POLL_SEC="${POLL_SEC:-10}"
BRANCH="${BRANCH:-main}"
CI_BRANCH="${CI_BRANCH:-ci-results}"
SDP_ENV="${SDP_ENV:-$HOME/qnx800/qnxsdp-env.sh}"

if [ -z "$QNX_IP" ]; then
    echo "Usage: QNX_IP=<target-ip> $0" >&2
    exit 2
fi

if [ -f "$SDP_ENV" ]; then
    # shellcheck disable=SC1090
    . "$SDP_ENV"
fi

publish_result() {
    result_file="$1"
    wt_dir=".ci-results-wt"

    if ! git rev-parse --verify "origin/$CI_BRANCH" >/dev/null 2>&1 && \
       ! git rev-parse --verify "$CI_BRANCH" >/dev/null 2>&1; then
        echo "[watch_deploy] ci branch '$CI_BRANCH' not found locally or on origin; skipping push" >&2
        return 0
    fi

    if [ ! -d "$wt_dir" ]; then
        git worktree add "$wt_dir" "$CI_BRANCH" >/dev/null 2>&1 || return 1
    fi

    mkdir -p "$wt_dir/ci-results"
    cat "$result_file" >> "$wt_dir/ci-results/latest.txt"
    (
        cd "$wt_dir"
        git add ci-results/latest.txt
        if ! git diff --cached --quiet; then
            git commit -m "ci: append target verification result"
            git push origin "$CI_BRANCH"
        fi
    )
}

run_cycle() {
    rev="$(git rev-parse --short HEAD)"
    tmp_log="$(mktemp)"
    {
        echo "=== $(date -u '+%Y-%m-%dT%H:%M:%SZ') commit=$rev ==="
        if make qnx && make deploy QNX_IP="$QNX_IP" QNX_USER="$QNX_USER" QNX_PORT="$QNX_PORT"; then
            if ssh -p "$QNX_PORT" "$QNX_USER@$QNX_IP" 'test -f /tmp/run_ci_suite.sh'; then
                ssh -p "$QNX_PORT" "$QNX_USER@$QNX_IP" 'sh /tmp/run_ci_suite.sh' || echo "RESULT: FAIL"
            else
                echo "DEPLOYED: ok (no /tmp/run_ci_suite.sh on target yet)"
            fi
        else
            echo "BUILD_OR_DEPLOY: FAIL"
        fi
    } >"$tmp_log" 2>&1 || true

    cat "$tmp_log"
    publish_result "$tmp_log" || echo "[watch_deploy] warning: failed to publish result" >&2
    rm -f "$tmp_log"
}

echo "[watch_deploy] watching branch '$BRANCH' for target $QNX_USER@$QNX_IP:$QNX_PORT (poll=${POLL_SEC}s)"
while true; do
    git fetch origin "$BRANCH" >/dev/null 2>&1 || true
    local_sha="$(git rev-parse HEAD 2>/dev/null || echo none)"
    remote_sha="$(git rev-parse "origin/$BRANCH" 2>/dev/null || echo "$local_sha")"

    if [ "$local_sha" != "$remote_sha" ]; then
        echo "[watch_deploy] new commit $remote_sha detected; pulling and running cycle"
        git pull --ff-only origin "$BRANCH"
        run_cycle
    fi
    sleep "$POLL_SEC"
done

