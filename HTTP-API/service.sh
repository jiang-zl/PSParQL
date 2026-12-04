#!/usr/bin/env bash
set -euo pipefail
umask 077
api=$(cd -- "$(dirname -- "$0")" && pwd -P)
repo=$(dirname -- "$api")
if [[ -r "$api/service.env" ]]; then set -a; source "$api/service.env"; set +a; fi
export PSPARQL_HTTP_STATE=${PSPARQL_HTTP_STATE:-"$HOME/.local/share/psparql-http"}
mkdir -p -- "$PSPARQL_HTTP_STATE"
PSPARQL_HTTP_STATE=$(cd -- "$PSPARQL_HTTP_STATE" && pwd -P)
state=$PSPARQL_HTTP_STATE
build="$state/build"
pidfile="$state/service.pid"
export PSPARQL_HTTP_PORT=${PSPARQL_HTTP_PORT:-8080} PSPARQL_HTTP_HOST=${PSPARQL_HTTP_HOST:-0.0.0.0}
export PSPARQL_FS=${PSPARQL_FS:-hdfs} PSPARQL_THREADS=${PSPARQL_THREADS:-4}
python=${PSPARQL_PYTHON:-python3}
exec 9>"$state/control.lock"
flock 9

pid_of_service() {
    [[ -r "$pidfile" ]] || return 1
    local pid args
    read -r pid < "$pidfile" || return 1
    [[ $pid =~ ^[0-9]+$ && -r /proc/$pid/cmdline ]] || return 1
    args=$(tr '\0' '\n' 2>/dev/null < "/proc/$pid/cmdline") || return 1
    [[ $'\n'"$args"$'\n' == *$'\n'"$api/server.py"$'\n'"$state"$'\n'* ]] || return 1
    printf '%s\n' "$pid"
}
need() { command -v -- "$1" >/dev/null || { echo "Missing executable: $1" >&2; return 1; }; }
prepare() {
    mkdir -p "$build"
    need "$python"; "$python" -c 'import sqlite3,sys; assert sys.version_info >= (3,8), "Python 3.8+ required"'
    export MPICH_HOME=${MPICH_HOME:-/opt/mpich} HADOOP_HOME=${HADOOP_HOME:-/opt/hadoop}
    export PATH="$MPICH_HOME/bin:$HADOOP_HOME/bin:$PATH"
    export HADOOP_CONF_DIR=${HADOOP_CONF_DIR:-"$HADOOP_HOME/etc/hadoop"}
    export LD_LIBRARY_PATH="${LD_LIBRARY_PATH:+$LD_LIBRARY_PATH:}$MPICH_HOME/lib"
    export PSPARQL_MPIEXEC=${PSPARQL_MPIEXEC:-mpiexec}
    need "$PSPARQL_MPIEXEC"
    if [[ -z ${JAVA_HOME:-} && -x /usr/lib/jvm/java-8-openjdk-amd64/bin/java ]]; then export JAVA_HOME=/usr/lib/jvm/java-8-openjdk-amd64; fi
    if [[ -z ${JAVA_HOME:-} ]] && command -v java >/dev/null; then
        JAVA_HOME=$(dirname "$(dirname "$(readlink -f "$(command -v java)")")")
        if [[ $JAVA_HOME == */jre && -x ${JAVA_HOME%/jre}/bin/javac ]]; then JAVA_HOME=${JAVA_HOME%/jre}; fi
        export JAVA_HOME
    fi
    export PSPARQL_JAVA=${PSPARQL_JAVA:-${JAVA_HOME:+$JAVA_HOME/bin/}java}
    need "$PSPARQL_JAVA"
    if [[ -z ${PSPARQL_PARSER_CP:-} ]]; then
        if [[ -z ${JENA_HOME:-} ]]; then
            if command -v qparse >/dev/null; then JENA_HOME=$(dirname "$(dirname "$(readlink -f "$(command -v qparse)")")")
            else
                for candidate in /opt/apache-jena*; do [[ -d "$candidate/lib" ]] && JENA_HOME="$candidate"; done
            fi
        fi
        [[ -d "${JENA_HOME:-}/lib" && -n ${JENA_HOME:-} ]] || { echo 'Set JENA_HOME to the Apache Jena installation' >&2; return 1; }
        local javac=${JAVAC:-${JAVA_HOME:+$JAVA_HOME/bin/}javac}
        if [[ ! -f "$build/QueryParser.class" || "$api/QueryParser.java" -nt "$build/QueryParser.class" ]]; then
            need "$javac"
            "$javac" -encoding UTF-8 -source 8 -target 8 -cp "$JENA_HOME/lib/*" -d "$build" "$api/QueryParser.java"
        fi
        export PSPARQL_PARSER_CP="$build:$JENA_HOME/lib/*"
    fi
    if [[ -z ${PSPARQL_CONVERTER:-} ]]; then
        export PSPARQL_CONVERTER="$build/data_proc"
        if [[ ! -x $PSPARQL_CONVERTER || "$repo/data_proc/data_proc.cpp" -nt $PSPARQL_CONVERTER ]]; then
            need pkg-config; need "${CXX:-c++}"
            pkg-config --exists raptor2 || { echo 'Install the Raptor 2 development package (libraptor2-dev)' >&2; return 1; }
            "${CXX:-c++}" -std=c++11 -O2 "$repo/data_proc/data_proc.cpp" $(pkg-config --cflags --libs raptor2) -o "$build/data_proc.tmp"
            mv -f "$build/data_proc.tmp" "$PSPARQL_CONVERTER"
        fi
    fi
    need "$PSPARQL_CONVERTER"
    if [[ $(printf '%s\n' '"ok"' | "$PSPARQL_CONVERTER" --values) != "2:ok" ]]; then
        echo 'Rebuild data_proc with SELECT value decoding support' >&2; return 1
    fi
    if [[ $PSPARQL_FS == local ]]; then
        export PSPARQL_RANKS=${PSPARQL_RANKS:-1}
        export PSPARQL_IMPORT_ROOT=${PSPARQL_IMPORT_ROOT:-"$state/imports"}; mkdir -p "$PSPARQL_IMPORT_ROOT"
        if [[ -z ${PSPARQL_RUNNER:-} ]]; then
            export PSPARQL_RUNNER="$build/run"
            if [[ ! -x $PSPARQL_RUNNER ]] || [[ -n $(find "$repo/app_gmatch" "$repo/system" "$repo/benchmarks/local_hdfs" \
                         \( -name '*.h' -o -name 'run.cpp' \) -newer "$PSPARQL_RUNNER" -print -quit) ]]; then
                need "${MPICXX:-mpic++}"
                "${MPICXX:-mpic++}" -std=c++11 -O2 -pthread -Wno-deprecated -I"$repo/benchmarks/local_hdfs" -I"$repo/system" \
                    "$repo/app_gmatch/run.cpp" -o "$build/run.tmp"
                mv -f "$build/run.tmp" "$PSPARQL_RUNNER"
            fi
            cp "$repo/app_gmatch/run.profiles" "$build/run.profiles"
        fi
    elif [[ $PSPARQL_FS == hdfs ]]; then
        export PSPARQL_RANKS=${PSPARQL_RANKS:-12} PSPARQL_HOSTS=${PSPARQL_HOSTS:-"$HOME/hosts12"}
        export PSPARQL_HDFS=${PSPARQL_HDFS:-hdfs}
        need "$PSPARQL_HDFS"; [[ -r "$PSPARQL_HOSTS" ]] || { echo "Missing host file $PSPARQL_HOSTS" >&2; return 1; }
        if [[ -z ${PSPARQL_HDFS_URI:-} ]]; then
            PSPARQL_HDFS_URI=$("$PSPARQL_HDFS" getconf -confKey fs.defaultFS)
        fi
        export PSPARQL_HDFS_URI
        "$python" -c 'import os,sys,urllib.parse as u; p=u.urlsplit(os.environ["PSPARQL_HDFS_URI"]); sys.exit(0 if p.scheme=="hdfs" and p.netloc and p.path in ("","/") and not p.query and not p.fragment else "Set PSPARQL_HDFS_URI to the cluster hdfs://nameservice")'
        local first_host
        first_host=$("$PSPARQL_MPIEXEC" -f "$PSPARQL_HOSTS" -n 1 hostname)
        [[ "$first_host" == "$(hostname)" ]] || { echo "Rank 0 must run on $(hostname); host file starts on $first_host" >&2; return 1; }
        if [[ -z ${PSPARQL_RUNNER:-} ]]; then
            local cli="$repo/app_gmatch/run_psparql.sh"
            if [[ ! -e $cli ]]; then install -m 755 "$api/cluster-launch.sh" "$cli"; fi
            export PSPARQL_RUNNER="$repo/app_gmatch/run"
            source "$api/cluster-launch.sh"
            local stamp
            stamp="$(sha256sum "$repo"/app_gmatch/{run.cpp,Makefile,run.profiles,*.h} "$repo"/system/{*.h,subgraph/*.h,util/*.h} "$PSPARQL_HOSTS" | sha256sum) $PSPARQL_RANKS"
            if [[ ! -x "$repo/app_gmatch/run" || ! -f "$build/cluster.version" || $(cat "$build/cluster.version") != "$stamp" ]] ||
               ! PSPARQL_REPO="$repo" bash "$repo/scripts/update_cluster.sh" --verify; then
                PSPARQL_REPO="$repo" bash "$repo/scripts/update_cluster.sh" --current
                printf '%s\n' "$stamp" > "$build/cluster.version"
            fi
        fi
    else echo 'PSPARQL_FS must be hdfs or local' >&2; return 2; fi
    [[ $PSPARQL_RANKS =~ ^[1-9][0-9]*$ && $PSPARQL_THREADS =~ ^[1-9][0-9]*$ ]] || {
        echo 'PSPARQL_RANKS and PSPARQL_THREADS must be positive integers' >&2; return 1; }
    need "$PSPARQL_RUNNER"
    export PSPARQL_QUERY_PROFILES=${PSPARQL_QUERY_PROFILES:-"$repo/app_gmatch/run.profiles"}
}
start() {
    local pid
    if pid=$(pid_of_service); then echo "Running (PID $pid)"; return; fi
    prepare
    rm -f -- "$state/ready"
    setsid "$python" -u "$api/server.py" "$state" </dev/null >>"$state/service.log" 2>&1 9>&- &
    pid=$!; printf '%s\n' "$pid" > "$pidfile"
    for ((i=0; i<300; i++)); do
        if [[ -f "$state/ready" && $(cat "$state/ready") == "$pid" ]] && kill -0 "$pid" 2>/dev/null; then
            echo "Listening on $PSPARQL_HTTP_HOST:$PSPARQL_HTTP_PORT (PID $pid), log: $state/service.log"; return
        fi
        kill -0 "$pid" 2>/dev/null || { tail -n 12 "$state/service.log" >&2; return 1; }
        sleep 0.1
    done
    stop
    echo "Startup timed out. See $state/service.log" >&2; return 1
}
stop() {
    local pid
    if ! pid=$(pid_of_service); then echo 'Stopped'; return; fi
    kill -TERM -- "-$pid" 2>/dev/null || true
    for ((i=0; i<150; i++)); do
        pid_of_service >/dev/null || break
        sleep 0.1
    done
    if pid_of_service >/dev/null; then
        kill -KILL -- "-$pid" 2>/dev/null || true
        for ((i=0; i<30; i++)); do pid_of_service >/dev/null || break; sleep 0.1; done
        if pid_of_service >/dev/null; then echo "Service PID $pid is still exiting" >&2; return 1; fi
    fi
    rm -f -- "$pidfile" "$state/ready"
    echo 'Stopped'
}
case ${1:-} in
    start) start ;;
    stop) stop ;;
    restart) stop; start ;;
    status) if pid=$(pid_of_service); then echo "Running (PID $pid)"; else echo 'Stopped'; exit 3; fi ;;
    *) echo "Usage: $0 {start|stop|restart|status}" >&2; exit 2 ;;
esac
