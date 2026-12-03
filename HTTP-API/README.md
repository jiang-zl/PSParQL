# PSParQL HTTP demo

在 master 上启动一次服务，其他机器通过 HTTP 提交 RDF 数据源和 SPARQL 查询。建库较慢，`POST /load_db/` 返回作业号。**`POST /query/` 是同步调用，每个请求等待自己的匹配数，完成就返回**。状态查询和不同客户端的请求可以并发。一组 MPI rank 依次执行同一个库的查询，基础图常驻到版本切换或服务关闭。

## 集群上一键启停

用平时运行 PSParQL 的 Hadoop 账号操作。默认沿用 MPICH、`~/hosts12`、12 个进程和每进程 4 个线程。hosts 文件第一个主机必须是运行 HTTP 服务的 master，rank 0 经 master 的私有 Unix 套接字与 HTTP 进程通信。

```bash
cd ~/PSParQL-revise
git pull --ff-only origin revise
./HTTP-API/service.sh start
./HTTP-API/service.sh status
```

关闭或重启各用一条命令。

```bash
~/PSParQL-revise/HTTP-API/service.sh stop
~/PSParQL-revise/HTTP-API/service.sh restart
```

默认监听可信 demo 内网的 `0.0.0.0:8080`。客户端使用能到达 master 的主机名或 IP。已有库在重启后从最后发布的快照恢复，期间可查询恢复状态。默认状态目录为 `~/.local/share/psparql-http`，服务日志在其中的 `service.log`，每个版本的 MPI 日志在 `snapshots/<库名>/<版本>/mpi.log`。

第一次启动会编译主节点的词项转换器和 ARQ 解析助手，并用项目现有的集群更新脚本安装当前检出的原生引擎。后续启动校验各 MPI rank 的程序和配置。需要 Linux、Bash、Python 3.8+（含 sqlite3）、JDK 的 java/javac、Apache Jena（已用 3.17 验证）、C++ 编译器、pkg-config 和 Raptor 2 开发包。集群构建还用到现有 Hadoop/libhdfs、MPICH、make，以及原部署使用的共享目录或 SSH。HTTP 端使用 Python 标准库。

如安装目录与默认值不同，可在 master 创建 `HTTP-API/service.env`。启停脚本会读取这个本机文件。

```bash
PSPARQL_HTTP_HOST=0.0.0.0
PSPARQL_HTTP_PORT=8080
HADOOP_HOME=/opt/hadoop
MPICH_HOME=/opt/mpich
JAVA_HOME=/usr/lib/jvm/java-8-openjdk-amd64
JENA_HOME=/opt/apache-jena-3.17.0
PSPARQL_HOSTS="$HOME/hosts12"
PSPARQL_RANKS=12
PSPARQL_THREADS=4
```

`PSPARQL_HDFS_ROOT` 是服务账号可写的 HDFS 快照目录，默认 `/user/<服务账号>/psparql-http`，用 hadoop 账号时是 `/user/hadoop/psparql-http`。启动时从 Hadoop 的 `fs.defaultFS` 取得 HDFS 地址，也可显式设置 `PSPARQL_HDFS_URI=hdfs://master:9000`。文件命令和原生 MPI 引擎使用同一地址。`PSPARQL_HTTP_STATE` 可以指向有足够导入暂存空间的本地持久盘。每个就绪库占用一组 MPI 进程，`PSPARQL_MAX_DATABASES` 控制常驻库数量，默认 2，大图可按集群内存设置成 1。导入编码一次执行一个。更换设置后执行 `restart`。

## 从另一台机器用 curl 演示

先在有 HDFS 权限的机器上准备一次小数据。文件包含同城的双向配偶，以及两名演员参演同一部电影的记录。[示例 RDF](demo.nt)

```bash
cd ~/PSParQL-revise
hdfs dfs -mkdir -p /user/hadoop/psparql-demo
hdfs dfs -put -f HTTP-API/demo.nt /user/hadoop/psparql-demo/demo.nt
```

在客户端建库。请求体传 HDFS URI，原始图由 master 读取。

```bash
API=http://master:8080
curl -sS "$API/load_db/" -H 'Content-Type: application/json' \
  -H 'Idempotency-Key: demo-import-01' \
  -d '{"database":"demo","source":{"format":"ntriples","uri":"hdfs:///user/hadoop/psparql-demo/demo.nt"}}'

curl -sS "$API/load_db/?database=demo"
```

首个响应是 `202`，包含 `load_id`、目标版本和 `Location`。可用 `GET /load_db/?load_id=<load_id>` 看此次作业。库状态为 `ready` 表示所有 rank 已完成加载和分区，可以执行查询。

下面直接发送集群双向 Q4 的六个条件，示例图返回 `"match_count":"2"`。换成同一版本的完整 YAGO2 数据时，以该数据的参考计数验收。

```bash
curl -sS "$API/query/" -H 'Content-Type: application/json' --data-binary @- <<'JSON'
{
  "database": "demo",
  "sparql": "PREFIX y: <http://yago-knowledge.org/resource/> SELECT ?n1 ?n2 WHERE { ?a y:isMarriedTo ?b . ?b y:isMarriedTo ?a . ?a y:wasBornIn ?c . ?b y:wasBornIn ?c . ?a y:hasPreferredName ?n1 . ?b y:hasPreferredName ?n2 . }"
}
JSON
```

成功响应包含 `query_id`、`database`、固定的 `version`、`status=succeeded`、十进制字符串 `match_count`、实际执行的 `plan` 以及分项耗时 `timing_ms`。同一查询的最终记录可用 `GET /query/?query_id=<query_id>` 再取。两个 POST 均支持 `Idempotency-Key`，同库同操作的重复请求复用原作业。同键不同参数返回 `409`。省略查询版本时，接单即绑定当前就绪版本。[完整接口契约](openapi.yaml)

## 接口支持的输入

| 接口 | 输入与行为 |
|---|---|
| `POST /load_db/` | `database` 和 `source`。格式 `ntriples` 接收未压缩的 N-Triples 文件或目录。格式 `psparql_snapshot` 接收完整快照的 `manifest.json` URI |
| `GET /load_db/` | 提供 `load_id` 查看作业，或提供 `database` 查看活动版本、库状态和最近加载号 |
| `POST /query/` | `database`、`sparql`，可选 `version`、`result_mode: "count"`。成功同步返回 `200` |
| `GET /query/` | 传 `query_id` 返回已保存的状态、结果或错误。读取失败作业的状态本身返回 `200` |

查询支持默认图上非空、连通、固定谓词的基本图模式，最多 128 个不同三元组条件。支持 PREFIX、普通 SELECT 投影、SELECT * 和单个无分组 COUNT(*)。对普通投影返回保留重复绑定的行数。ARQ 校验完整查询，对变量谓词、DISTINCT、FILTER、OPTIONAL、UNION、属性路径、命名图及其他超出范围的构造返回 `422 UNSUPPORTED_QUERY`。合法必需条件中的常量或谓词查不到时，成功返回 `"0"`。语法错误为 `400`，未知库或作业为 `404`，未就绪或版本冲突为 `409`，切换或恢复期间为 `503`。同时执行和排队的查询上限由 `PSPARQL_QUERY_CAPACITY` 设置，默认 32，满时返回 `429`。

## 数据和运行状态

- **建库。** 复用 `data_proc --terms data` 的 Raptor 词项处理。master 逐文件读取暂存的 RDF，用 SQLite 分配 ID 并在磁盘上排序、去重。主体和宾语共享顶点编号，谓词独立编号，数据空白节点按源文档区分。生成约 64 MiB 的整数邻接分片，上传至独立版本目录。
- **查询。** master 的常驻 ARQ 进程解析 SPARQL，`data_proc --terms query` 与建库使用相同规范化。查询只读该版本的 `terms.sqlite`，变量 ID 只在本请求内有效。HTTP 通过 RDF 谓词、常量、方向、共享变量识别登记候选，引擎再次验证形状和布局。五边和六边的 YAGO Q4 有独立登记。LUBM Q3 对应本仓库登记的三条件版本。[Jena ARQ](https://jena.apache.org/documentation/query/arq-query-eval.html) · [LUBM 工作负载](https://github.com/ecrc/rdf-exp/tree/f39596d3d86bd7fca88208add5f94a3e782e256d/queries/individual/lubm10240/string)
- **计算。** 常驻入口为 `run --serve DATA THREADS SOCKET_PATH`。一个数据库版本启动一组 MPI 进程，复用原有图分区、查询计划、YAGO 算子、QPMH 和通用匹配器。每次查询独立建立计划和计数状态。每个会话在 MPI 日志中记录一次 `RESIDENT_GRAPH`，可用来核对分片打开次数、分区次数和 rank 0 PID。
- **快照。** `manifest.json` 含 `format_version: 1`、`codec: "raptor2-nt-v1"`、`triples`、`dictionary` 和 `graph`。`dictionary` 指向 `terms.sqlite`，`graph` 列出 `graph/part-*.adj`，每项都有 `file` 与 `sha256`。字典表是 `terms(ns INTEGER,id INTEGER,term TEXT)`，两个唯一键是 `(ns,id)` 和二进制比较的 `(ns,term)`。顶点命名空间为 0，谓词为 1。加载成功的作业提供 `manifest_uri`，可直接用于再次挂载。
- **切换与恢复。** 导入前后核对源文件清单，HDFS 输入同时比较文件校验和。切换前排空已经接单的旧版本查询。新引擎发送 READY 后，目录库以事务发布活动版本。导入失败保留旧版本，并回收失败作业的临时制品。HTTP 重启时重新校验已发布的清单、词典以及准确的图分片集合，然后重新挂载。HDFS 模式在恢复时下载一次快照以复核 SHA-256，这是冷恢复开销。运行中被中断的作业标记为失败，已经落盘的结果继续可读。已有活动库数量超过新配置的常驻库上限时，启动脚本会报告所需容量。
- **已有的 YAGO2 整数图。** `/yago2/YAGO2.txt` 是邻接编码。要让任意新 SPARQL 使用它，需要当次编码配套的顶点和谓词映射。只有整数图时，从原始 RDF 走 `ntriples` 导入即可成对生成图和词典。既有 CLI 仍可运行已编码的查询。

## 本地复验

`PSPARQL_FS=local` 使用仓库提供的本地文件适配器和真正的 MPI 进程。把原始文件放入 `PSPARQL_IMPORT_ROOT` 指定的目录（默认是状态目录的 `imports`），在请求中传绝对 `file:///` URI。已有 MPI C++ 编译器时，启动脚本也会为这个模式构建引擎。完整端到端测试会自行建立临时状态目录，使用 curl 测试并发、同步等待、快照导入、版本切换和进程中断，完成后关闭测试服务。

```bash
python3 tests/http_demo.py
```

已构建的环境可用 `PSPARQL_RUNNER`、`PSPARQL_CONVERTER`、`PSPARQL_MPIEXEC`、`PSPARQL_JAVA` 和 `PSPARQL_PARSER_CP` 指定现成的二进制或 Java 类路径。自定义 runner 应同时支持 `--serve` 并将所有参数传给对应版本的 PSParQL 引擎。
