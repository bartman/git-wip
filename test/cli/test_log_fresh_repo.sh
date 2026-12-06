#!/usr/bin/env bash
# Regression tests for issue #7: git-wip log misbehaving on fresh
# repositories (single commit), in particular with file pathspecs.
source "$(dirname "$0")/lib.sh"

create_test_repo
RUN git config user.email "test@example.com"
RUN git config user.name "Test User"

# Fresh repo: exactly one commit.
RUN "echo v1 >file.txt"
RUN git add file.txt
RUN git commit -m initial

RUN "echo v2 >>file.txt"
RUN "$GIT_WIP" save "\"WIP one\""

# -------------------------------------------------------------------------
# log shows the wip commit even though the repo has only one work commit

RUN "$GIT_WIP" log
EXP_grep "WIP one"
# the root commit itself must not appear as a wip commit
RUN "$GIT_WIP" log -1
EXP_grep "WIP one"
EXP_grep -v "initial"

# -------------------------------------------------------------------------
# log with a file pathspec: pathspecs must come AFTER the revisions,
# otherwise git treats everything after `--` as paths and logs full history
# (in a fresh repo that surfaced the root commit instead of the wip commit).

RUN "$GIT_WIP" log -- file.txt
EXP_grep "WIP one"
EXP_grep -v "initial"

RUN "$GIT_WIP" log -1 -- file.txt
EXP_grep "WIP one"

# a path that matches nothing shows no wip commits
RUN "$GIT_WIP" log -- other.txt
EXP_none

# combining pretty/stat with a pathspec still works
RUN "$GIT_WIP" log -p -- file.txt
EXP_grep "WIP one"
EXP_grep -v "initial"

RUN "$GIT_WIP" log -s -- file.txt
EXP_grep "WIP one"
EXP_grep "file.txt"

# -------------------------------------------------------------------------
# pathspec with spaces in the filename must survive shell quoting

RUN "echo v2 >\"my file.txt\""
# Pass the file explicitly (as the editor plugins do) so the test does not
# depend on ambient git-wip.save=untracked/all configuration.
RUN "$GIT_WIP" save "\"WIP spaces\"" -- "\"my file.txt\""

RUN "$GIT_WIP" log -- "\"my file.txt\""
EXP_grep "WIP spaces"
EXP_grep -v "WIP one"

# second wip commit on top of the fresh-repo single-commit base
RUN "echo v3 >>file.txt"
RUN "$GIT_WIP" save "\"WIP two\""

RUN "$GIT_WIP" log -- file.txt
EXP_grep "WIP two"
EXP_grep "WIP one"

echo "OK: $TEST_NAME"