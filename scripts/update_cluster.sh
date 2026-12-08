#!/usr/bin/env bash
# Run on master as the same user that launches PSParQL.
set -euo pipefail

repo=${PSPARQL_REPO:-"$HOME/PSParQL-revise"}
hosts=${PSPARQL_HOSTS:-"$HOME/hosts12"}
ranks=${PSPARQL_RANKS:-12}
cd -- "$repo"
app="$(pwd -P)/app_gmatch"
if [[ ${1:-} != --verify && ! -e "$app/run_psparql.sh" && ! -L "$app/run_psparql.sh" ]]; then
    install -m 755 HTTP-API/cluster-launch.sh "$app/run_psparql.sh"
fi
[[ -x "$app/run_psparql.sh" ]] || { echo "Missing site launcher: $app/run_psparql.sh" >&2; exit 1; }
[[ -r "$hosts" ]] || { echo "Missing MPI host file: $hosts" >&2; exit 1; }

export HADOOP_HOME=${HADOOP_HOME:-/opt/hadoop}
export JAVA_HOME=${JAVA_HOME:-/usr/lib/jvm/java-8-openjdk-amd64}
export MPICH_HOME=${MPICH_HOME:-/opt/mpich}
export PATH="$MPICH_HOME/bin:$PATH"
export LD_LIBRARY_PATH="${LD_LIBRARY_PATH:+$LD_LIBRARY_PATH:}$HADOOP_HOME/lib/native:$JAVA_HOME/jre/lib/amd64/server:$JAVA_HOME/lib/server:$MPICH_HOME/lib"

verify='cd "$1" && test -x run && test -x run_psparql.sh && printf "%s\n" "$2" | sha256sum --check --status'
check_cluster() {
    "${PSPARQL_MPIEXEC:-mpiexec}" -f "$hosts" -n "$ranks" /bin/bash -c "$verify" _ "$app" "$manifest"
}
if [[ ${1:-} == --verify && $# == 1 ]]; then
    manifest=$(cd "$app" && sha256sum run run.profiles)
    check_cluster
    exit
fi
if [[ ${1:-} == --current && $# == 1 ]]; then
    target=$(git rev-parse HEAD)
elif [[ $# == 0 ]]; then
    git fetch origin refs/heads/master:refs/remotes/origin/master
    target=$(git rev-parse refs/remotes/origin/master)
else
    echo "usage: update_cluster.sh [--current|--verify]" >&2
    exit 2
fi
git merge-base --is-ancestor HEAD "$target" || {
    echo "This checkout has commits outside origin/master. Check git status before updating." >&2
    exit 1
}

stage=$(mktemp -d "$(pwd -P)/.psparql-update.XXXXXX")
saved=()
restore_local_files() {
    local path backup=''
    for path in "${saved[@]}"; do
        [[ -e "$stage/local/$path" || -L "$stage/local/$path" ]] || continue
        if [[ ! -e "$path" && ! -L "$path" ]]; then
            mkdir -p -- "$(dirname -- "$path")" && mv -- "$stage/local/$path" "$path" || return 1
        elif ! cmp -s -- "$stage/local/$path" "$path"; then
            if [[ -z $backup ]]; then
                backup=$(mktemp -d "$(pwd -P)/.psparql-backup.XXXXXX") || return 1
                echo "Previous local files saved in $backup"
            fi
            mkdir -p -- "$backup/$(dirname -- "$path")" && mv -- "$stage/local/$path" "$backup/$path" || return 1
        fi
    done
    saved=()
}
cleanup() {
    local status=$?
    if restore_local_files; then
        rm -rf -- "$stage"
    else
        echo "Local backup retained in $stage/local" >&2
        status=1
    fi
    exit "$status"
}
trap cleanup EXIT

# A failed compilation leaves the installed engine in place.
mkdir -p "$stage/build/app_gmatch"
if [[ ${1:-} == --current ]]; then
    cp -a system "$stage/build/system"
    cp app_gmatch/{run.cpp,Makefile,*.h} "$stage/build/app_gmatch/"
else
    git archive "$target" app_gmatch system | tar -x -C "$stage/build"
fi
make -B -C "$stage/build/app_gmatch" run

# Keep local research files and cluster outputs when the incoming commit
# retires them. Adopt matching untracked files from an earlier installation.
git diff --no-renames --name-status -z --diff-filter=AD HEAD "$target" > "$stage/paths"
while IFS= read -r -d '' change && IFS= read -r -d '' path; do
    [[ -f "$path" && ! -L "$path" ]] || continue
    if [[ $change == D ]]; then
        case "$path" in
            docs/*|benchmark/*|benchmarks/*|sample_data/*|test/*|tests/*) ;;
            app_gmatch/report/*|app_gmatch/partition[0-9]*.txt|app_gmatch/hs_err_pid*.log|app_gmatch/.host.swp|app_gmatch/1|app_gmatch/run-backup) ;;
            *) continue ;;
        esac
        git diff --cached --quiet -- "$path" || continue
    else
        if git ls-files --error-unmatch -- "$path" >/dev/null 2>&1; then continue; fi
        if [[ $path != app_gmatch/run.profiles ]] && ! cmp -s "$path" <(git show "$target:$path"); then continue; fi
    fi
    mkdir -p -- "$stage/local/$(dirname -- "$path")"
    saved+=("$path")
    mv -- "$path" "$stage/local/$path"
done < "$stage/paths"
if [[ ${1:-} != --current ]]; then git -c merge.autoStash=false merge --ff-only "$target"; fi
restore_local_files

# Rename on the target filesystem so a running process keeps its old inode.
binary=$(mktemp "$app/.run-update.XXXXXX")
if ! install -m 755 "$stage/build/app_gmatch/run" "$binary" || ! mv -f -- "$binary" "$app/run"; then
    rm -f -- "$binary"
    exit 1
fi
manifest=$(cd "$app" && sha256sum run run.profiles)

if ! check_cluster; then
    # Independent container filesystems receive the master's build over SSH.
    # A container with its own site launcher keeps its environment settings.
    remote_install='set -e
        mkdir -p -- "$1"
        cd "$1"
        tmp=$(mktemp -d .run-update.XXXXXX)
        trap '\''rm -rf -- "$tmp"'\'' EXIT
        tar -xf - -C "$tmp"
        (cd "$tmp" && printf "%s\n" "$2" | sha256sum --check --status)
        if [[ ! -e run_psparql.sh && ! -L run_psparql.sh ]]; then mv -- "$tmp/run_psparql.sh" run_psparql.sh; fi
        test -x run_psparql.sh
        mv -f -- "$tmp/run.profiles" run.profiles
        mv -f -- "$tmp/run" run'
    # ssh passes a single command through the login shell (which may be sh).
    quote_remote() { printf "'%s'" "${1//\'/\'\\\'\'}"; }
    remote_args="_ $(quote_remote "$app") $(quote_remote "$manifest")"
    check_cmd="bash -c $(quote_remote "$verify") $remote_args"
    copy_cmd="bash -c $(quote_remote "$remote_install") $remote_args"
    awk '{sub(/#.*/, ""); if (NF) {h=$1; sub(/:[0-9]+$/, "", h); if (!seen[h]++) print h}}' "$hosts" > "$stage/hosts"
    while IFS= read -r host; do
        if ssh -n -o BatchMode=yes -- "$host" "$check_cmd"; then continue; fi
        echo "Installing on $host"
        tar -chf - -C "$app" run run.profiles run_psparql.sh | ssh -o BatchMode=yes -- "$host" "$copy_cmd"
    done < "$stage/hosts"
    check_cluster
fi
if [[ ${1:-} == --current ]]; then target="working tree based on $target"; fi
printf 'PSParQL %s ready on all %s MPI ranks.\n' "$target" "$ranks"
