#!/usr/bin/env bash
# Source on master for HTTP ranks, or install as the CLI launcher on a fresh checkout.
set -e
export HADOOP_HOME=${HADOOP_HOME:-/opt/hadoop}
export JAVA_HOME=${JAVA_HOME:-/usr/lib/jvm/java-8-openjdk-amd64}
export MPICH_HOME=${MPICH_HOME:-/opt/mpich}
export HADOOP_CONF_DIR=${HADOOP_CONF_DIR:-"$HADOOP_HOME/etc/hadoop"}
CLASSPATH="${CLASSPATH:+$CLASSPATH:}$HADOOP_CONF_DIR"
for jar in "$HADOOP_HOME"/share/hadoop/{common,hdfs}/{lib/,}*.jar; do
    [[ ! -f $jar ]] || CLASSPATH="$CLASSPATH:$jar"
done
export CLASSPATH
export LD_LIBRARY_PATH="${LD_LIBRARY_PATH:+$LD_LIBRARY_PATH:}$HADOOP_HOME/lib/native:$JAVA_HOME/jre/lib/amd64/server:$JAVA_HOME/lib/server:$MPICH_HOME/lib"
export LIBHDFS_OPTS="${LIBHDFS_OPTS:--Djava.library.path=$HADOOP_HOME/lib/native}"
if [[ ${BASH_SOURCE[0]} == "$0" ]]; then exec "$(dirname "$(readlink -f "$0")")/run" "$@"; fi
