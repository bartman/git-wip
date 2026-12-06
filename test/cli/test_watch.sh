#!/usr/bin/env bash
source "$(dirname "$0")/lib.sh"

create_test_repo
RUN git config user.email "test@example.com"
RUN git config user.name "Test User"
# Isolate from the user's global git-wip config (see test_save_file.sh)
RUN git config git-wip.save tracked

RUN "echo base > file_a"
RUN git add file_a
RUN git commit -m initial

# Run `git-wip watch` in the background with a bounded lifetime and a change
# injected mid-flight.  Watch output goes to $OUT for debugging.
run_watch() {
    "$GIT_WIP" watch --exit-after 3 "$@" >"$OUT" 2>&1 &
    WPID=$!
    sleep 0.5
}

finish_watch() {
    if ! wait $WPID; then
        warn "watch exited non-zero"
        cat "$OUT" >&2
        exit 1
    fi
}

# -------------------------------------------------------------------------
# --help

RUN "$GIT_WIP" watch --help
EXP_grep "Usage: git-wip watch"

# unknown option is rejected
_RUN "$GIT_WIP" watch --bogus-option
[ "$(cat "$RC")" != 0 ] || handle_error

# -------------------------------------------------------------------------
# basic: a change to a tracked file creates a wip commit

run_watch
echo modified >> file_a
finish_watch

RUN git log --format=%s -1 wip/master
EXP_text "watch: file_a"

RUN git show wip/master:file_a
EXP_grep "^modified$"

# -------------------------------------------------------------------------
# untracked files in the default set are captured too

RUN "echo untracked > file_new"

run_watch
echo more >> file_new
finish_watch

RUN git ls-tree --name-only wip/master
EXP_grep "^file_new$"

# -------------------------------------------------------------------------
# --command failure: wip save happens, but no real commit on master

RUN git checkout -- file_a
RUN rm -f file_new
master_before="$(git rev-parse master)"

run_watch --command "exit 3"
echo fails-command >> file_a
finish_watch

master_after="$(git rev-parse master)"
[ "$master_before" = "$master_after" ] || {
    warn "master moved although --command failed"
    handle_error
}
# wip commit was still created
RUN git log --format=%s -1 wip/master
EXP_grep "^watch:"

# -------------------------------------------------------------------------
# --command success + --success-commit: real commit on master, clean tree

RUN git checkout -- file_a

run_watch --command "true" --success-commit --commit-message "auto: tests passed"
echo real-change >> file_a
finish_watch

RUN git log --format=%s -1 master
EXP_text "auto: tests passed"

# working tree (tracked files) must be clean after the success commit
RUN git status --short
EXP_none

# -------------------------------------------------------------------------
# stdin mode: only the listed files are watched

RUN git checkout -q -b stdin-branch
RUN "echo base_b > file_b"
RUN git add file_b
RUN git commit -m add-file-b

"$GIT_WIP" watch - --exit-after 3 >"$OUT" 2>&1 <<EOF &
file_a
EOF
WPID=$!
sleep 0.5
echo stdin-change-a >> file_a
echo stdin-change-b >> file_b
finish_watch

RUN git show wip/stdin-branch --stat
# file_a was watched → captured; file_b was not → must not appear
EXP_grep "file_a"
EXP_grep -v "file_b"

echo "OK: $TEST_NAME"