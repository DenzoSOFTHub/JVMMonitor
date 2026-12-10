# JVMMonitor 1.3.0 — Installation, Configuration and User Manual

## 1. Introduction

JVMMonitor monitors, profiles and diagnoses running Java applications. An **agent** runs inside the monitored JVM and collects data. A **collector** (Swing GUI or command-line console) connects to the agent over TCP, stores the data in memory, draws charts and runs automatic diagnostic rules.

### 1.1 Components

| Component | File | Runs on | Purpose |
|---|---|---|---|
| Java agent | jvmmonitor-agent.jar | Any JVM, Java 8+ | Portable agent (MXBeans + bytecode instrumentation). Recommended. |
| Native agent (Linux) | jvmmonitor.so | Linux x86_64 HotSpot/OpenJDK | JVMTI agent: low-overhead CPU sampling, exceptions, locks, debugger |
| Native agent (Windows) | jvmmonitor.dll | Windows x86_64 HotSpot/OpenJDK | Same as above for Windows |
| Collector | jvmmonitor.jar | Java 8+ desktop or server | GUI, CLI, demo mode, decompiler |

Data flow: JVM → agent modules → ring buffer → TCP → collector → in-memory event store → GUI / CLI / diagnosis engine.

### 1.2 Which agent to use

- **Java agent**: works on every JVM vendor and operating system. Gives memory, GC, threads, CPU, OS metrics, JVM configuration, class histogram, deadlock detection, CPU sampling, JMX browser and bytecode instrumentation (JDBC, HTTP, messaging, mail, cache, disk and socket I/O, scheduling). Use it by default.
- **Native agent**: needs Linux or Windows x86_64 and a HotSpot-based JVM. Adds safepoint-free CPU sampling (AsyncGetCallTrace), exception and lock events with stack traces, native memory, safepoint and string-table statistics, breakpoints, field watches and the remote debugger.

Only one agent can run in a JVM at a time on the same port.

## 2. Requirements

- Collector: Java 8 or later. The GUI needs a graphical display; the CLI works over SSH.
- Java agent: Java 8 or later on the monitored JVM.
- Native agent: Linux x86_64 (glibc) or Windows x86_64; HotSpot/OpenJDK 6 or later.
- Network: the collector must reach the agent TCP port (default 9090).
- Runtime attach: the collector must run as the same operating-system user as the target JVM.

## 3. Installation

### 3.1 From the release

1. Download the release files from the GitHub release page of the project (*JVMMonitor v1.3.0*): jvmmonitor.jar, jvmmonitor-agent.jar, jvmmonitor.so and/or jvmmonitor.dll.
2. Copy the agent file to the machine that runs the application, for example into /opt/jvmmonitor or C:\jvmmonitor.
3. Copy jvmmonitor.jar to the machine you will use for monitoring.
4. No other installation step and no third-party library is needed.

### 3.2 Build from source

All builds run on Linux. Install the build tools (Ubuntu/Debian):

    sudo apt-get install -y build-essential gcc-mingw-w64-x86-64 default-jdk maven

Then run in the project folder:

    make              # native agents (.so + .dll), collector and Java agent
    make test         # C unit tests + collector tests
    cd java-agent && mvn test   # Java agent tests

The files are written to the dist folder: dist/jvmmonitor.jar, dist/jvmmonitor-agent.jar, dist/linux/jvmmonitor.so and dist/windows/jvmmonitor.dll.

### 3.3 Try it without an application (demo mode)

    java -jar jvmmonitor.jar

Then press the green **Demo Agent** button. A simulated agent starts inside the collector and every tab fills with realistic synthetic data. From the command line:

    java -cp jvmmonitor.jar it.denzosoft.jvmmonitor.demo.DemoAgent 9090

starts a stand-alone demo agent on port 9090 for CLI or GUI connections.

## 4. Starting the agent

### 4.1 At JVM startup

Java agent:

    java -javaagent:/opt/jvmmonitor/jvmmonitor-agent.jar=port=9090 -jar your-app.jar

Native agent (Linux / Windows):

    java -agentpath:/opt/jvmmonitor/jvmmonitor.so=port=9090 -jar your-app.jar
    java -agentpath:C:\jvmmonitor\jvmmonitor.dll=port=9090 -jar your-app.jar

### 4.2 Attach to a running JVM

From the GUI: toolbar **Attach**, select the process, choose the agent type (Java agent is recommended, Native agent, or Custom file) and the port. The dialog shows whether the agent file was found and whether an agent already listens on that port.

From the CLI:

    java -jar jvmmonitor.jar list                     # list local JVMs
    java -jar jvmmonitor.jar attach <pid> --port 9090 # inject the Java agent and connect

With the JDK tools (native agent): use key:value options, because jcmd parses key=value itself and passes only the key to the agent:

    jcmd <pid> JVMTI.agent_load /opt/jvmmonitor/jvmmonitor.so port:9091

On JDK 21 and later the JVM prints a warning when an agent is loaded dynamically. To accept dynamic loading explicitly, add this flag to the application command line:

    -XX:+EnableDynamicAgentLoading

### 4.3 Connect the collector

    java -jar jvmmonitor.jar                          # GUI, then Connect (host + port)
    java -jar jvmmonitor.jar connect 10.0.0.5 9090    # CLI connected to a remote agent

## 5. Configuration

### 5.1 Agent options

Options follow the agent path, comma-separated: -javaagent:jvmmonitor-agent.jar=port=9191,bind=127.0.0.1. Both agents accept key=value and key:value.

| Option | Agent | Default | Description |
|---|---|---|---|
| port | both | 9090 | TCP port the agent listens on |
| bind | both | all interfaces | Listen address, for example 127.0.0.1 to accept local collectors only |
| loglevel | both | info | error, info, debug (native also: support) |
| logfile | native | jvmmonitor-agent.log | Native agent log file |
| interval | native | 10 | CPU sampling interval in ms |
| monitor_interval | both | 2000 | Memory and thread polling interval in ms |
| interval | Java | 2000 | Same as monitor_interval |
| sample_interval | Java | 50 | CPU sampling interval in ms |
| shutdowndump | native | false | true: write jvmmonitor-crash-<timestamp>.txt on every JVM exit |

The native agent always writes jvmmonitor-oom-<timestamp>.txt when the JVM runs out of heap or threads (at most once per minute).

### 5.2 Modules

Agents collect data in modules. **Core modules** start automatically so that the Dashboard is always populated: memory, GC, threads, CPU usage, OS metrics, JVM configuration (Java agent); memory, threads, CPU, os, threadcpu, network (native agent). **On-demand modules** are activated from the GUI (yellow bar with an Enable button on the Exceptions, Locks and Network tabs, Tools → Agent Modules) or from the CLI:

    enable exceptions 1                 # level 1 = statistical
    enable locks 2 --duration 600       # level 2 = detailed, auto-off after 10 minutes
    disable exceptions
    modules                             # list modules, levels and status

Levels: 0 = off, 1 = statistical, 2 = detailed, 3 = surgical (with --target class.method). A module enabled with a duration switches off by itself; a core module never drops below its startup level.

### 5.3 Collector settings

The **Settings** tab has four sub-tabs: Connection (host and port), GUI & Instrumentation (refresh interval, default application packages, parameter capture and maximum value length), Alarm Thresholds (every diagnostic threshold) and Import / Export (save and load connection, GUI, instrumentation and threshold settings to a single .settings file). The CLI offers the same through settings show | set <key> <value> | save <file> | load <file> and threshold show | set | save | load.

### 5.4 Security

The agent protocol has **no authentication and no encryption**. Anyone who can reach the port can read monitoring data, decompile classes, set breakpoints and detach the agent. Therefore:

- In production start the agent with bind=127.0.0.1 and connect through an SSH tunnel: ssh -L 9090:127.0.0.1:9090 user@server, then connect the collector to 127.0.0.1:9090.
- If the agent must listen on a network interface, restrict the port with a firewall to the monitoring hosts.
- Parameter capture in instrumentation can record personal data contained in method arguments and SQL statements: enable it only when needed and limit the value length.

## 6. Using the GUI

The toolbar contains **Connect**, **Attach**, **Disconnect**, **Demo Agent** and **Refresh**. The status bar shows the connected process and JVM. All panels update in the background, so every tab is current when you open it.

**Dashboard** — six live charts (thread states, CPU, allocation rate, disk I/O, network segments, heap with live data set), the summary line and the active alarms.

![Dashboard](images/dashboard.png)

**Memory** — heap and non-heap usage, allocation rate and live data set after full GC. Sub-tabs: class histogram (Request Histogram, with deltas between snapshots), old-generation objects, leak suspects, memory pools, big objects, allocation recording.

![Memory](images/memory.png)

**GC Analysis** — every collection as a rectangle (width = pause, height = freed memory), CPU vs. GC correlation, promotion rate and GC throughput, with the event list and per-collector statistics.

![GC Analysis](images/gc_analysis.png)

**Threads** — thread state distribution over time, thread activity by layer and the thread table with states and daemon flag.

![Threads](images/threads.png)

**CPU Usage** — system and JVM CPU with moving averages, CPU breakdown with the top five operating-system processes, per-thread CPU, hot threads and a spike log.

![CPU Usage](images/cpu_usage.png)

**CPU Profiler** — press **Start Recording**, run the workload, press **Stop Recording**. The result is shown as a flame graph, a call tree and a hot-method list. The native agent samples continuously without safepoint bias; the Java agent samples only threads that actually used CPU.

**Exceptions** — needs the exceptions module (press Enable). Shows the exception rate, the most frequent exception classes, hotspots by code location and recent events with stack traces and source lines.

![Exceptions](images/exceptions.png)

**Network** — TCP segments, retransmissions and resets, the connection table with queues and service detection, and warnings for stuck or leaking connections.

![Network](images/network.png)

**Locks** — needs the locks module. Contention rate, most contended monitors and hotspots by code location.

![Locks](images/locks.png)

**Integration** and **Messaging** — external systems grouped by address and protocol, queue depth, rates and consumer lag (JMS, Kafka, RabbitMQ).

**Instrumentation** — enter the application packages, select the probes and press **Start Instrumentation**. Results: completed traces (double-click opens the trace analysis with call tree, aggregation, SQL, exceptions and HTTP details), running requests, method profiler, JDBC monitor, HTTP profiler, disk I/O, socket I/O and all events. **Stop** restores the original bytecode.

![Instrumentation](images/instrumentation.png)

Available probes: jdbc (JDBC/JPA statements, connections and data sources), http (HttpURLConnection requests), messaging (JMS MessageProducer.send and MessageConsumer.receive), jms_ops (JMS connection, session, producer, consumer and queue operations), mail (JavaMail Transport.send), cache (JCache javax.cache get/put), disk_io (file streams and RandomAccessFile), socket_io (sockets), scheduling (Timer, ScheduledThreadPoolExecutor, Spring TaskScheduler, EJB timers, Quartz). Interface targets also match their implementations, for example every JDBC driver. Methods of the application packages (controllers, services) are timed as well.

**System** — process memory, file descriptors, OS threads and TCP states; safepoint statistics; processes, native memory, class loaders and JIT compiler.

![System](images/system.png)

**Debugger** (native agent) — enable the debugger, set a breakpoint on class and line (optionally with a condition), inspect variables, watch expressions and suspended threads. The source is decompiled on the fly.

![Debugger](images/debugger.png)

**Tools** — heap dump, thread control and thread dump, monitor map, object lifetime, hot swap, agent modules, auto-diagnostics, alarm configuration, session save/load, field watch, deadlock detection, GC root analysis and JVM configuration.

![Tools](images/tools.png)

**JMX Browser** — press Refresh to load the MBean tree grouped by domain; select an MBean to read its attributes (composite values are expanded).

## 7. Using the CLI

Start the console with java -jar jvmmonitor.jar cli, or directly connected with connect <host> <port> or attach <pid>. Type help for the full list.

| Command | Description |
|---|---|
| status | Overview: heap, event counters, alarms |
| memory, gc, gcdetail | Heap and non-heap, growth rate, GC frequency, pauses, throughput |
| threads, cpu | Thread table, CPU usage and hot threads |
| exceptions, locks, network | Need the matching module enabled |
| queues, integration | Messaging and external systems |
| os, processes, jit, classloaders | Operating system and JVM internals |
| nativemem, safepoints, histogram | Native memory, safepoints, class histogram |
| profiler start / stop / hotmethods | CPU sampling profiler |
| instrument start [packages] [probes] | Example: instrument start com.myapp jdbc,http |
| instrument stop / events / jdbc / http | Stop instrumentation or show its data |
| diagnose, alarms | Run all diagnostic rules, show active alarms |
| enable / disable / modules | Module control |
| classes [package], decompile <class> | Class list and decompiler |
| save [file], load <file>, export [file] | Session file (.jvmsession.gz) and HTML report |
| watch <command> [seconds] | Repeat a command, for example watch cpu 2 |
| disconnect / detach / quit | Leave the agent running / stop the agent completely / exit |

**disconnect** only closes the collector connection. **detach** stops all agent modules, closes the port and releases the agent memory; the agent can be attached again later.

## 8. Diagnostics and alarms

The diagnosis engine evaluates its rules continuously and shows findings in the Dashboard alarms, Tools → Auto-Diagnostics and the CLI (diagnose, alarms). Rules cover GC pressure and tuning (full-GC storms, explicit System.gc(), promotion pressure), heap growth, thread contention and deadlocks, exception storms and recurring bugs, class-loader leaks, safepoint pauses, CPU saturation and runaway threads, connection leaks, response-time degradation and risky JVM flags (heap sizing, HeapDumpOnOutOfMemoryError, MaxMetaspaceSize, deprecated collectors, JDWP enabled). Every threshold can be changed in Settings → Alarm Thresholds or with threshold set.

## 9. Performance impact

| Configuration | Typical overhead |
|---|---|
| Agent loaded, no collector connected | Near zero |
| Core modules (Dashboard) | About 1-2% CPU, 2-5 MB memory |
| On-demand modules | 2-15% depending on module and level |
| Class histogram | One-shot heap walk, 0.5-5 s pause |
| Debugger | Zero until a breakpoint is hit |
| Instrumentation | A few microseconds per instrumented call |

Use detach to remove all overhead without restarting the application.

## 10. Troubleshooting

| Symptom | Solution |
|---|---|
| Collector cannot connect | Check that the agent port is listening (ss -ltn or netstat), the bind address and the firewall. The agent log shows the address it listens on. |
| Native agent ignores port in jcmd | Use port:9091 instead of port=9091 with jcmd JVMTI.agent_load. |
| Port already in use | Another agent or program uses the port: choose another port option. |
| Attach fails | Run the collector as the same user as the target JVM; on JDK 21+ consider the flag shown in section 4.2. |
| Exceptions / Locks / Network tab empty | Enable the module with the Enable button or the enable command. |
| CPU profiler shows no samples | Press Start Recording before the workload; with the Java agent only threads using CPU are sampled. |
| Instrumentation shows no events | Check the application packages and probes; press Start Instrumentation after the classes are loaded or keep it running while they load. |
| Native agent log | jvmmonitor-agent.log in the working directory of the JVM (option logfile). |
| Out-of-memory analysis | Native agent: jvmmonitor-oom-<timestamp>.txt in the working directory of the JVM. |

---

JVMMonitor is developed by DenzoSOFT. This manual describes version 1.3.0.
