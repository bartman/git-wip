// cmd_watch.cpp — `git-wip watch`: watch files for changes and create WIP
// commits automatically (issue #57).
//
// Uses Linux inotify (see fs_watch.hpp).  File sets come from three sources:
//   1. explicit file arguments (before or after `--`)
//   2. stdin when `-` is given (e.g. `git ls-files | git-wip watch -`)
//   3. the default set: tracked index entries + untracked non-ignored files
//
// On change the batch of modified files is saved in-process via SaveCmd
// (with --editor, so "no changes" is silent).  Optional --command hook runs
// a shell command after saving and can create a real commit on success.

#include "cmd_watch.hpp"

#include "cmd_save.hpp"
#include "fs_watch.hpp"
#include "git_guards.hpp"
#include "git_helpers.hpp"
#include "string_helpers.hpp"

#include "spdlog/spdlog.h"

#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <poll.h>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

#include "print_compat.hpp"

namespace {

// Events within this window are coalesced into a single save (entr -a
// disables this).
constexpr int kDebounceMs = 100;

struct WatchOptions {
    bool watch_dirs      = false; // -d/--dir
    bool no_coalesce     = false; // -a/--no-coalesce
    bool non_interactive = false; // -n/--non-interactive (never read stdin tty)
    bool postpone        = false; // -p/--postpone initial --command run
    bool clear           = false; // -c/--clear screen before --command
    std::string shell_cmd;        // -s/--shell: run instead of saving
    std::string command;          // --command: run after saving
    bool success_commit = false;  // --success-commit
    std::string commit_message;   // --commit-message
    double exit_after   = -1.0;   // --exit-after (test hook)
    bool read_stdin     = false;  // `-` argument
};

// ---------------------------------------------------------------------------
// Shell helpers
// ---------------------------------------------------------------------------

// Single-quote `s` for safe inclusion in a shell command line.
std::string shell_quote(const std::string &s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'')
            out += "'\\''";
        else
            out += c;
    }
    out += "'";
    return out;
}

// Replace whole-token "/_" occurrences in `cmd` with the shell-quoted
// `file` (entr semantics).  Token = delimited by start/end/space.
std::string expand_underscore(const std::string &cmd, const std::string &file) {
    auto is_space = [](char c) { return c == ' ' || c == '\t'; };
    std::string out;
    size_t i = 0;
    while (i < cmd.size()) {
        bool token = cmd.compare(i, 2, "/_") == 0
                     && (i == 0 || is_space(cmd[i - 1]))
                     && (i + 2 == cmd.size() || is_space(cmd[i + 2]));
        if (token) {
            out += shell_quote(file);
            i += 2;
        } else {
            out += cmd[i++];
        }
    }
    return out;
}

// Run `argv` via fork/execvp, waiting for completion.
// Returns the exit status, or 128+signal if killed by a signal.
int run_command(const std::vector<const char *> &argv) {
    pid_t pid = fork();
    if (pid < 0) {
        spdlog::error("fork failed: {}", std::strerror(errno));
        return -1;
    }
    if (pid == 0) {
        execvp(argv[0], const_cast<char *const *>(argv.data()));
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
        spdlog::error("waitpid failed: {}", std::strerror(errno));
        return -1;
    }
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    if (WIFSIGNALED(status))
        return 128 + WTERMSIG(status);
    return -1;
}

// ---------------------------------------------------------------------------
// Default file set: tracked index entries + untracked, non-ignored files.
// Paths are relative to the workdir root.
// ---------------------------------------------------------------------------
std::vector<std::string> default_file_set(git_repository *repo) {
    std::vector<std::string> files;
    std::unordered_set<std::string> seen;

    // Tracked: everything in the index.
    GitIndexGuard idx_guard;
    if (git_repository_index(idx_guard.ptr(), repo) == 0) {
        git_index *idx = idx_guard.get();
        size_t n = git_index_entrycount(idx);
        for (size_t i = 0; i < n; ++i) {
            const git_index_entry *e = git_index_get_byindex(idx, i);
            if (e && e->path && seen.insert(e->path).second)
                files.emplace_back(e->path);
        }
    } else {
        spdlog::warn("watch: cannot read index: {}", git_error_str());
    }

    // Untracked (honouring .gitignore via GIT_STATUS_OPT_INCLUDE_UNTRACKED).
    git_status_options opt = GIT_STATUS_OPTIONS_INIT;
    opt.show  = GIT_STATUS_SHOW_INDEX_AND_WORKDIR;
    opt.flags = GIT_STATUS_OPT_INCLUDE_UNTRACKED;

    git_status_list *list = nullptr;
    if (git_status_list_new(&list, repo, &opt) == 0) {
        size_t n = git_status_list_entrycount(list);
        for (size_t i = 0; i < n; ++i) {
            const git_status_entry *e = git_status_byindex(list, i);
            if (!e || !(e->status & GIT_STATUS_WT_NEW))
                continue;
            const git_diff_file *new_file =
                e->index_to_workdir ? &e->index_to_workdir->new_file : nullptr;
            if (new_file && new_file->path && new_file->path[0] != '\0'
                && seen.insert(new_file->path).second)
                files.emplace_back(new_file->path);
        }
        git_status_list_free(list);
    } else {
        spdlog::warn("watch: cannot scan untracked files: {}", git_error_str());
    }

    return files;
}

} // namespace

// ---------------------------------------------------------------------------
// Usage
// ---------------------------------------------------------------------------
static void print_watch_usage() {
    std::println("Usage: git-wip watch [options] [-] [-- <file>...]");
    std::println("       git ls-files | git-wip watch -");
    std::println();
    std::println("Watch files and automatically create WIP commits when they change.");
    std::println();
    std::println("Without arguments, watches all tracked and untracked (non-ignored) files.");
    std::println("With '-', reads a newline-separated file list from stdin.");
    std::println();
    std::println("Options:");
    std::println("  -d, --dir             also watch parent directories; track files added/removed");
    std::println("  -a, --no-coalesce     act on every event (default: coalesce within {} ms)",
                 kDebounceMs);
    std::println("  -n, --non-interactive never read the terminal (parity with entr -n)");
    std::println("  -p, --postpone        do not run --command until the first change");
    std::println("  -c, --clear           clear the screen before running --command");
    std::println("  -s, --shell <cmd>     run <cmd> via $SHELL on each change instead of saving;");
    std::println("                        the triggering file is available as $0");
    std::println("      --command <cmd>   run <cmd> via sh after saving; '/_' expands to the file");
    std::println("      --success-commit  create a real commit when --command exits 0");
    std::println("      --commit-message <msg>  message for --success-commit (default: the command)");
    std::println("      --exit-after <sec>      quit after <sec> seconds (for testing)");
    std::println("  -h, --help            show this help");
    std::println();
    std::println("Keys:  <space> save immediately    q quit");
    std::println();
    std::println("Note: entr's -r, -x and -z are not supported (yet).");
}

// ---------------------------------------------------------------------------
// Success commit: when --command passes, commit the worktree state (tracked
// changes only, like `git commit -a`) on the work branch.  The wip branch
// becomes stale; the next `save` resets it automatically.
// ---------------------------------------------------------------------------
static int do_success_commit(git_repository *repo, const BranchNames &bn,
                             const WatchOptions &opt) {
    auto work_last = resolve_oid(repo, bn.work_ref);
    if (!work_last) {
        spdlog::error("watch: cannot resolve {}", bn.work_ref);
        return 1;
    }

    GitCommitGuard head_commit;
    if (git_commit_lookup(head_commit.ptr(), repo, &*work_last) < 0) {
        spdlog::error("watch: cannot look up {}: {}", bn.work_ref, git_error_str());
        return 1;
    }

    GitTreeGuard head_tree;
    if (git_commit_tree(head_tree.ptr(), head_commit.get()) < 0) {
        spdlog::error("watch: cannot get HEAD tree: {}", git_error_str());
        return 1;
    }

    // Build the new tree in the in-memory index: HEAD tree + tracked changes.
    git_oid new_tree_oid{};
    {
        GitIndexGuard idx_guard;
        if (git_repository_index(idx_guard.ptr(), repo) < 0) {
            spdlog::error("watch: cannot get index: {}", git_error_str());
            return 1;
        }
        git_index *idx = idx_guard.get();

        if (git_index_read_tree(idx, head_tree.get()) < 0) {
            spdlog::error("watch: cannot read HEAD tree into index: {}", git_error_str());
            return 1;
        }

        git_strarray dot{nullptr, 0};
        if (git_index_update_all(idx, &dot, nullptr, nullptr) < 0) {
            spdlog::error("watch: cannot stage changes: {}", git_error_str());
            git_index_read(idx, 1);
            return 1;
        }
        if (git_index_write_tree(&new_tree_oid, idx) < 0) {
            spdlog::error("watch: cannot write tree: {}", git_error_str());
            git_index_read(idx, 1);
            return 1;
        }
    }

    // Nothing changed?  Skip the commit.
    if (git_oid_equal(&new_tree_oid, git_commit_tree_id(head_commit.get()))) {
        spdlog::debug("watch: success-commit: nothing to commit");
        return 0;
    }

    GitTreeGuard new_tree_obj;
    if (git_tree_lookup(new_tree_obj.ptr(), repo, &new_tree_oid) < 0) {
        spdlog::error("watch: cannot look up new tree: {}", git_error_str());
        return 1;
    }

    GitSignatureGuard sig;
    if (git_signature_default(sig.ptr(), repo) < 0)
        git_signature_now(sig.ptr(), "git-wip", "git-wip@localhost");

    std::string msg = opt.commit_message.empty()
                          ? first_line(opt.command.c_str())
                          : opt.commit_message;

    git_oid new_commit_oid{};
    {
        const git_commit *parents[] = {head_commit.get()};
        // update_ref = "HEAD" moves the work branch and records a reflog.
        if (git_commit_create(&new_commit_oid, repo, "HEAD",
                              sig.get(), sig.get(), nullptr,
                              msg.c_str(), new_tree_obj.get(),
                              1, parents) < 0) {
            spdlog::error("watch: cannot create commit: {}", git_error_str());
            return 1;
        }
    }

    // Resync the on-disk index with the new commit (like `git commit` does):
    // the index must match the committed tree, not the pre-commit state.
    {
        GitIndexGuard idx_guard;
        GitTreeGuard new_tree;
        if (git_repository_index(idx_guard.ptr(), repo) == 0
            && git_tree_lookup(new_tree.ptr(), repo, &new_tree_oid) == 0) {
            git_index_read_tree(idx_guard.get(), new_tree.get());
            if (git_index_write(idx_guard.get()) < 0)
                spdlog::warn("watch: cannot resync index: {}", git_error_str());
        }
    }

    std::println("watch: committed {} — {}", oid_to_short_hex(&new_commit_oid), msg);
    spdlog::debug("watch: success-commit: new head {}", oid_to_hex(&new_commit_oid));
    return 0;
}

// ---------------------------------------------------------------------------
// WatchCmd::run
// ---------------------------------------------------------------------------
int WatchCmd::run(int argc, char *argv[]) {
    // -----------------------------------------------------------------------
    // 1. --help early
    // -----------------------------------------------------------------------
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--help" || a == "-h") {
            print_watch_usage();
            return 0;
        }
    }

    // -----------------------------------------------------------------------
    // 2. Parse options (manual, per house style)
    // -----------------------------------------------------------------------
    WatchOptions opt;
    std::vector<std::string> file_args;
    bool past_dashdash = false;

    auto need_value = [&](int &i) -> const char * {
        if (++i >= argc) {
            spdlog::error("git-wip watch: missing value for {}", argv[i - 1]);
            return nullptr;
        }
        return argv[i];
    };

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (past_dashdash) {
            file_args.push_back(a);
            continue;
        }
        if (a == "--") {
            past_dashdash = true;
        } else if (a == "-") {
            opt.read_stdin = true;
        } else if (a == "-d" || a == "--dir") {
            opt.watch_dirs = true;
        } else if (a == "-a" || a == "--no-coalesce") {
            opt.no_coalesce = true;
        } else if (a == "-n" || a == "--non-interactive") {
            opt.non_interactive = true;
        } else if (a == "-p" || a == "--postpone") {
            opt.postpone = true;
        } else if (a == "-c" || a == "--clear") {
            opt.clear = true;
        } else if (a == "-s" || a == "--shell") {
            if (auto *v = need_value(i)) opt.shell_cmd = v; else return 1;
        } else if (a == "--command") {
            if (auto *v = need_value(i)) opt.command = v; else return 1;
        } else if (a == "--success-commit") {
            opt.success_commit = true;
        } else if (a == "--commit-message") {
            if (auto *v = need_value(i)) opt.commit_message = v; else return 1;
        } else if (a == "--exit-after") {
            if (auto *v = need_value(i)) {
                opt.exit_after = std::atof(v);
            } else return 1;
        } else if (a == "-r" || a == "-x" || a == "-z") {
            spdlog::error("git-wip watch: {} is not supported (yet)", a);
            return 1;
        } else if (!a.empty() && a[0] == '-') {
            spdlog::error("git-wip watch: unknown option '{}'", a);
            return 1;
        } else {
            file_args.push_back(a);
        }
    }

    if (!opt.shell_cmd.empty() && !opt.command.empty()) {
        spdlog::error("git-wip watch: use either --shell or --command, not both");
        return 1;
    }
    if (opt.success_commit && opt.command.empty()) {
        spdlog::error("git-wip watch: --success-commit requires --command");
        return 1;
    }

    // -----------------------------------------------------------------------
    // 3. Open repository, check preconditions
    // -----------------------------------------------------------------------
    GitLibGuard git_lib_guard;

    GitRepoGuard repo_guard;
    if (git_repository_open_ext(repo_guard.ptr(), ".", 0, nullptr) < 0) {
        spdlog::error("not a git repository: {}", git_error_str());
        return 1;
    }
    git_repository *repo = repo_guard.get();

    if (git_repository_is_bare(repo)) {
        spdlog::error("cannot use in a bare repository");
        return 1;
    }

    auto bn = resolve_branch_names(repo);
    if (!bn) {
        spdlog::error("git-wip requires a local branch");
        return 1;
    }

    const char *workdir_cstr = git_repository_workdir(repo);
    if (!workdir_cstr) {
        spdlog::error("repository has no workdir");
        return 1;
    }
    std::filesystem::path workdir = std::filesystem::canonical(workdir_cstr);
    std::filesystem::path cwd     = std::filesystem::current_path();

    auto to_abs = [&](const std::string &rel) -> std::string {
        return (workdir / rel).string();
    };
    auto to_cwd_rel = [&](const std::string &abs) -> std::string {
        std::error_code ec;
        auto rel = std::filesystem::relative(abs, cwd, ec);
        return ec || rel.empty() ? abs : rel.string();
    };

    // -----------------------------------------------------------------------
    // 4. Build the file set
    // -----------------------------------------------------------------------
    // Explicit files (arguments + stdin), as absolute paths.
    std::vector<std::string> explicit_abs;

    if (opt.read_stdin) {
        std::string line;
        while (std::getline(std::cin, line)) {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            if (line.empty())
                continue;
            explicit_abs.push_back(
                std::filesystem::weakly_canonical(cwd / line).string());
        }
    }
    for (const auto &f : file_args) {
        explicit_abs.push_back(
            std::filesystem::weakly_canonical(cwd / f).string());
    }

    // Desired membership set (absolute paths).
    //
    // An explicit file list (arguments or stdin) replaces the default set —
    // entr semantics: watch exactly what you gave.  With -d, directory
    // tracking also recognises the default set (files added to or removed
    // from the directory).
    auto desired_set = [&]() {
        std::unordered_set<std::string> desired;
        if (!explicit_abs.empty()) {
            for (const auto &f : explicit_abs)
                desired.insert(f);
            if (opt.watch_dirs)
                for (const auto &rel : default_file_set(repo))
                    desired.insert(to_abs(rel));
        } else {
            for (const auto &rel : default_file_set(repo))
                desired.insert(to_abs(rel));
        }
        return desired;
    };

    // -----------------------------------------------------------------------
    // 5. Set up inotify
    // -----------------------------------------------------------------------
    FsWatch watch;
    if (!watch.open()) {
        spdlog::error("watch: inotify_init failed: {}", std::strerror(errno));
        return 1;
    }

    // Files currently under watch (absolute paths).
    std::set<std::string> m_files;
    // Number of watched files per watched directory (for -d refcounting).
    std::unordered_map<std::string, int> m_dir_refs;
    // Paths with pending changes, awaiting the debounce window.
    std::set<std::string> pending;
    std::string last_changed; // absolute path of the most recent change

    bool warned_watch_limit = false;

    auto add_dir_ref = [&](const std::string &abs_file) {
        if (!opt.watch_dirs)
            return;
        std::string dir = std::filesystem::path(abs_file).parent_path().string();
        if (m_dir_refs[dir]++ == 0) {
            if (watch.add(dir, FsWatch::kDirMask) < 0) {
                spdlog::warn("watch: cannot watch directory '{}': {} "
                             "(consider raising fs.inotify.max_user_watches)",
                             dir, std::strerror(errno));
                m_dir_refs[dir]--;
            }
        }
    };

    auto remove_file_watch = [&](const std::string &abs_file) {
        watch.remove_path(abs_file);
        m_files.erase(abs_file);
        pending.erase(abs_file);
        std::string dir = std::filesystem::path(abs_file).parent_path().string();
        auto rit = m_dir_refs.find(dir);
        if (rit != m_dir_refs.end() && --rit->second <= 0) {
            watch.remove_path(dir);
            m_dir_refs.erase(rit);
        }
    };

    auto add_file_watch = [&](const std::string &abs_file, bool queue = false) -> bool {
        if (m_files.count(abs_file))
            return true;
        std::error_code ec;
        if (!std::filesystem::is_regular_file(abs_file, ec))
            return false; // not there yet; picked up on a dir rescan
        if (watch.add(abs_file, FsWatch::kFileMask) < 0) {
            if (!warned_watch_limit) {
                spdlog::warn("watch: cannot watch '{}': {} "
                             "(consider raising fs.inotify.max_user_watches)",
                             abs_file, std::strerror(errno));
                warned_watch_limit = true;
            }
            return false;
        }
        m_files.insert(abs_file);
        add_dir_ref(abs_file);
        if (queue) {
            // A file that just appeared under a watched directory is a
            // change worth capturing immediately.
            pending.insert(abs_file);
            last_changed = abs_file;
        }
        return true;
    };

    // Rebuild the watch set from the current membership (default set ∪
    // explicit files).  Called on directory events with -d.
    auto rescan = [&]() {
        auto desired = desired_set();

        // Drop files that left the set.
        std::vector<std::string> to_remove;
        for (const auto &p : m_files)
            if (!desired.count(p))
                to_remove.push_back(p);
        for (const auto &p : to_remove)
            remove_file_watch(p);

        // Add files that joined the set.
        for (const auto &p : desired)
            add_file_watch(p, /*queue=*/true);

        spdlog::debug("watch: rescan → {} file(s) watched", m_files.size());
    };

    // Initial population.
    {
        auto desired = desired_set();
        for (const auto &p : desired)
            add_file_watch(p);
    }

    if (m_files.empty()) {
        spdlog::warn("watch: no files to watch");
        return 1;
    }

    spdlog::debug("watch: {} file(s) watched, branch='{}', wip_ref='{}'",
                  m_files.size(), bn->work_branch, bn->wip_ref);

    // -----------------------------------------------------------------------
    // 6. Batch processing: save (+ optional command)
    // -----------------------------------------------------------------------
    auto run_shell_mode = [&](const std::string &trigger) {
        const char *shell = std::getenv("SHELL");
        if (!shell || !*shell)
            shell = "/bin/sh";
        std::vector<const char *> cargv = {
            shell, "-c", opt.shell_cmd.c_str(), trigger.c_str(), nullptr};
        int rc = run_command(cargv);
        spdlog::debug("watch: shell command exited {}", rc);
    };

    auto process_batch = [&](bool force) {
        std::vector<std::string> batch(pending.begin(), pending.end());
        pending.clear();

        // --shell mode replaces the save entirely (entr parity).
        if (!opt.shell_cmd.empty()) {
            run_shell_mode(last_changed);
            return;
        }

        // --- save via SaveCmd (in-process) ---
        if (!batch.empty())
            last_changed = *batch.rbegin();

        std::string message;
        if (batch.empty()) {
            message = "watch: manual"; // space key with nothing pending
        } else if (batch.size() == 1) {
            message = "watch: " + to_cwd_rel(batch[0]);
        } else {
            message = std::format("watch: {} files", batch.size());
        }

        std::vector<std::string> argv_str;
        argv_str.reserve(batch.size() + 4);
        argv_str.emplace_back("save");
        argv_str.push_back(message);
        argv_str.push_back("--editor"); // quiet on "no changes"
        argv_str.push_back("--");
        for (const auto &f : batch)
            argv_str.push_back(to_cwd_rel(f));

        std::vector<char *> cargv;
        cargv.reserve(argv_str.size() + 1);
        for (auto &s : argv_str)
            cargv.push_back(s.data());
        cargv.push_back(nullptr);

        auto wip_before = resolve_oid(repo, bn->wip_ref);
        SaveCmd save;
        save.run(static_cast<int>(cargv.size()) - 1, cargv.data());
        auto wip_after = resolve_oid(repo, bn->wip_ref);

        if (wip_before && wip_after
            && !git_oid_equal(&*wip_before, &*wip_after)) {
            std::println("watch: saved {} — {}",
                         oid_to_short_hex(&*wip_after), first_line(message.c_str()));
        }

        // --- optional command hook ---
        if (!opt.command.empty()) {
            if (opt.clear)
                std::print("\033[2J\033[H");

            std::string cmd = expand_underscore(opt.command, last_changed);
            std::vector<const char *> cargv2 = {"sh", "-c", cmd.c_str(), nullptr};
            int crc = run_command(cargv2);
            spdlog::debug("watch: command exited {}", crc);

            if (crc == 0 && opt.success_commit)
                do_success_commit(repo, *bn, opt);
        }
    };

    // Initial --command run (entr runs the utility once on startup unless
    // -p/--postpone).  No save happens at startup.
    if (!opt.command.empty() && !opt.postpone) {
        std::vector<const char *> cargv = {"sh", "-c", opt.command.c_str(), nullptr};
        int crc = run_command(cargv);
        spdlog::debug("watch: initial command exited {}", crc);
        if (crc == 0 && opt.success_commit)
            do_success_commit(repo, *bn, opt);
    }

    // -----------------------------------------------------------------------
    // 7. Event loop
    // -----------------------------------------------------------------------
    const bool read_tty = !opt.non_interactive && isatty(STDIN_FILENO);
    auto start = std::chrono::steady_clock::now();
    auto last_event = start;

    while (true) {
        auto now = std::chrono::steady_clock::now();
        double elapsed = std::chrono::duration<double>(now - start).count();
        if (opt.exit_after >= 0 && elapsed >= opt.exit_after)
            break;

        // Poll timeout: debounce window, or block forever.
        int timeout_ms = -1;
        if (!pending.empty()) {
            if (opt.no_coalesce) {
                timeout_ms = 0;
            } else {
                auto since = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 now - last_event).count();
                timeout_ms = static_cast<int>(kDebounceMs - since);
                if (timeout_ms < 0)
                    timeout_ms = 0;
            }
        }
        if (opt.exit_after >= 0) {
            int remaining_ms =
                static_cast<int>((opt.exit_after - elapsed) * 1000);
            if (remaining_ms < 0)
                remaining_ms = 0;
            if (timeout_ms < 0 || remaining_ms < timeout_ms)
                timeout_ms = remaining_ms;
        }

        pollfd pfds[2];
        int nfds = 0;
        pfds[nfds++] = {watch.fd(), POLLIN, 0};
        if (read_tty)
            pfds[nfds++] = {STDIN_FILENO, POLLIN, 0};

        int prc = poll(pfds, static_cast<nfds_t>(nfds), timeout_ms);
        if (prc < 0) {
            if (errno == EINTR)
                continue;
            spdlog::error("watch: poll failed: {}", std::strerror(errno));
            return 1;
        }

        if (prc == 0) {
            // Timeout: debounce window expired → process the batch.
            if (!pending.empty())
                process_batch(false);
            continue;
        }

        if (pfds[0].revents & POLLIN) {
            auto events = watch.wait(0);
            last_event = std::chrono::steady_clock::now();

            for (const auto &e : events) {
                if (e.path.empty())
                    continue;

                if (e.mask & IN_IGNORED) {
                    // The kernel dropped a watch (file or directory deleted).
                    if (m_files.count(e.path)) {
                        remove_file_watch(e.path);
                    } else {
                        // Probably a watched directory died: drop every file
                        // under it.
                        std::vector<std::string> victims;
                        for (const auto &p : m_files)
                            if (std::filesystem::path(p).parent_path().string()
                                == e.path)
                                victims.push_back(p);
                        for (const auto &p : victims)
                            remove_file_watch(p);
                        m_dir_refs.erase(e.path);
                    }
                    continue;
                }

                if (!e.name.empty()) {
                    // Event from a directory watch → membership may have
                    // changed; rescan.
                    rescan();
                    continue;
                }

                if (e.mask & (IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_TO)) {
                    pending.insert(e.path);
                    last_changed = e.path;
                    // Re-add the watch in case the file was replaced (new
                    // inode, e.g. editors that write-and-rename).  inotify
                    // deduplicates identical watches.
                    watch.add(e.path, FsWatch::kFileMask);
                }
            }
        }

        if (read_tty && (pfds[1].revents & POLLIN)) {
            char c = 0;
            ssize_t n = read(STDIN_FILENO, &c, 1);
            if (n > 0) {
                if (c == 'q' || c == 'Q')
                    break;
                if (c == ' ')
                    process_batch(true); // save immediately
            }
        }
    }

    spdlog::debug("watch: exiting after watching {} file(s)", m_files.size());
    return 0;
}