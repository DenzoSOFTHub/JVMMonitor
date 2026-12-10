# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Build Commands

All builds run from Linux. Requires gcc, x86_64-w64-mingw32-gcc, JDK 8+, and Maven 3+.

```bash
make              # Build everything: Linux + Windows + Java collector
make linux        # Linux native agent only (dist/linux/jvmmonitor.so)
make windows      # Windows native agent only (dist/windows/jvmmonitor.dll)
make java         # Java collector only (dist/jvmmonitor.jar)
make java-agent   # Java agent only (dist/jvmmonitor-agent.jar)
make clean        # Clean all build artifacts
```

Install all build deps (Ubuntu/Debian):
```bash
sudo apt-get update && sudo apt-get install -y build-essential gcc-mingw-w64-x86-64 default-jdk maven
```

If `javac` is not on PATH: `export JAVA_HOME=/path/to/jdk`

## Test Commands

```bash
make test         # Run all tests (50 C + 141 Java collector)
cd java-agent && mvn test   # Java agent tests (32)
make test-c       # C agent unit tests only
make test-java    # Java collector tests only (mvn test in collector/)
cd collector && mvn test -Dtest=ProtocolDecoderTest   # Single test class
```

C tests use a custom framework in `agent/test/test_main.c`. Java tests use JUnit 4.

## Architecture

**Two-component system**: C native agent (JVMTI) + Java collector, communicating over a custom binary TCP protocol.

### Performance Impact
- Default polling interval: **2000ms** (aligned to collector GUI 2s refresh)
- Core overhead (Dashboard modules): **~1-2% CPU, ~2-5 MB RSS** — 5 core modules always on
- No collector connected: near-zero impact (ring buffer drained silently)
- On-demand modules add overhead only when enabled (2-15% depending on module)
- Histogram walks heap with pause (0.5-5s) — one-shot, not continuous
- Debugger pauses thread at breakpoint only — zero overhead otherwise
- JNI caching saves ~50 FindClass/GetMethodID calls per poll cycle in native agent
- Instrumentation resource counters add ~2μs per method call (ThreadMXBean queries)

### Native Agent (C) - TCP Server — Linux/Windows
- Version: 1.3.0. Entry points: `Agent_OnLoad` / `Agent_OnAttach` / `Agent_OnUnload`
- Lock-free SPSC ring buffer (uint32_t head/tail, spinlock-safe for SIGPROF) → TCP transport
- Wire protocol: big-endian binary, 10-byte header (magic `0x4A564D4D`, version, type, length)
- Protocol constants must stay in sync: `agent/include/jvmmon/protocol.h` ↔ `collector/.../protocol/ProtocolConstants.java`
- Crash handler: saves a diagnostic dump on JVMTI ResourceExhausted (`jvmmonitor-oom-<ts>.txt`, max 1/min); on VMDeath only with agent option `shutdowndump=true` (normal exit writes nothing). Never install SIGSEGV/SIGBUS/SIGFPE/SIGILL handlers: HotSpot uses them internally (implicit null checks, stack banging, safepoint polls) and replacing them kills the JVM
- Producers: ring buffer is SPSC, so all pushes go through `agent_send_message` (CAS spinlock). The SIGPROF handler must use `agent_send_message_try` (never spins, drops the sample)
- All JVM-attached native threads use `AttachCurrentThreadAsDaemon` (non-daemon threads keep the JVM alive). Transport send/recv threads are attached too, so command handlers can use JNI/JVMTI
- Thread IDs on the wire are `java.lang.Thread.getId()` (never a jthread reference address)
- Poll loops sleep with `jvmmon_sleep_while(&running, ms)` so stop/detach/VMDeath return within ~100 ms
- Capabilities: per-capability graceful degradation (each capability requested individually, missing ones skipped)
- Runtime injection (Agent_OnAttach) fully supported: AttachCurrentThread in thread_monitor and cpu_sampler, PushLocalFrame in jmx_reader. Produces Memory, Threads, CPU Usage, OS Metrics, GC events, Thread CPU.
- Auto-activated modules at startup (Dashboard data always available): `os`, `threadcpu`, `network`
- Agent options: `key=value` or `key:value`, comma-separated (`key:value` is required with `jcmd JVMTI.agent_load`, which swallows `key=value`)
- Late-attach CPU sample thread ids: native thread field of java.lang.Thread (`eetop` HotSpot, `threadRef` OpenJ9) maps JNIEnv to Thread.getId(); other VMs send 0 for pre-existing threads
- JNI method ID caching: memory_monitor, jmx_reader, exception_tracker, finalizer_tracker resolve FindClass/GetMethodID once, reuse every poll cycle
- PushLocalFrame/PopLocalFrame in all JNI-heavy functions (jmx_reader, finalizer_tracker, native_mem, string_table, gc_detail)
- EINTR/EAGAIN retry in socket send/recv (platform_linux.c)
- Module auto-disable timers: module_registry_check_timers() called from transport idle loop
- Detach command: shuts down agent completely (stops all modules, closes transport, zero overhead). Agent becomes dormant, restartable via re-attach. Different from disconnect (which only disconnects the collector).
- Rate limiter: atomic CAS for thread-safe exception throttling
- Transport: 100 Hz idle polling (10ms sleep)
- 15 activatable modules registered in module_registry
- JMX Browser: responds to `DIAG_CMD_JMX_LIST_MBEANS` (0x33) and `DIAG_CMD_JMX_GET_ATTRS` (0x34) via JNI MBeanServer calls

### Java Agent - TCP Server — Any JVM Platform
- Version: 1.3.0. Entry points: `premain` / `agentmain`
- Build: javac 12+ cannot target Java 6, so the `java12plus` POM profile emits Java 8 bytecode; build with JDK 8-11 for Java 6/7 bytecode
- Pure Java using `java.lang.management` MXBeans + `java.lang.instrument` + Javassist (shaded)
- Same binary TCP protocol as C agent — collector works unchanged
- 14 modules: memory, gc, threads, cpu_usage, thread_cpu, os, classloaders, jit, cpu_sampler, histogram, deadlock, instrumentation, jvmconfig, web_probe
- Core modules (always on, auto-activated): memory, gc, threads, cpu_usage, os, jvmconfig — Dashboard charts populate without user intervention
- Bytecode instrumentation via Javassist: 10 probes (JDBC, Spring, HTTP, Messaging, Mail, Cache, Disk I/O, Socket I/O, Scheduling, JMS Extended)
- Scheduling probe: ScheduledThreadPoolExecutor, java.util.Timer, Spring TaskScheduler, EJB TimerService (javax + jakarta), Quartz (Job.execute, Scheduler.scheduleJob/triggerJob/pauseJob/resumeJob/deleteJob)
- JMS Extended probe: ConnectionFactory.createConnection, Connection.start/close, createSession, Session.close/commit/rollback, createProducer/Consumer/Queue/Topic, QueueBrowser, Message.acknowledge
- Resource counters per instrumented method: allocatedBytes (ThreadMXBean.getThreadAllocatedBytes), blockedTimeMs, waitedTimeMs, cpuTimeNs (ThreadMXBean.getCurrentThreadCpuTime) — captured via ThreadLocal push/pop in InstrumentationRecorder
- ClassPool created fresh per transform (no classloader leak); interfaces and native methods skipped
- Probe matching includes subtypes (a class matches if it extends/implements a target), so interface targets (JDBC, JMS, Quartz...) fire on implementations
- JDK bootstrap/platform classes (FileInputStream, Socket, HttpURLConnection impl, Timer...) are instrumented through `boot/BootBridge`, installed only when disk_io/socket_io/http/scheduling is activated. Java 9+: renamed to `java.lang.JvmMonitorBootBridge` and defined in java.base by `BootClassDefiner`, loaded in an isolated loader so `java.lang` is opened only to that helper's module (no bootstrap-path append, so no CDS warning). Java 8 / failure: `appendToBootstrapClassLoaderSearch` fallback; agent threads are suppressed so the agent's own I/O is never recorded
- CPU sampler (on-demand `cpu_sampler` module, enabled by the collector's profiler Start via `AgentConnection.setCpuSampling`) samples only RUNNABLE non-agent threads whose CPU time advanced since the previous sample
- Injected code must not read method locals inside `addCatch` (Javassist does not expose them); timing lives in the recorder's per-thread frame stack
- Stop/Detach retransform the instrumented classes back to their original bytecode
- Payloads over 8192 bytes are dropped by MessageQueue; writers apply UTF-8 byte budgets
- Web Probe: automatic browser user action capture via Servlet bytecode injection + BeaconBridge (System.properties cross-classloader bridge)
- JvmConfigCollector: sends `RuntimeMXBean.getInputArguments()` + key system properties as `MSG_JVM_CONFIG` at startup (core)
- JMX Browser: handles `DIAG_CMD_JMX_LIST_MBEANS` / `DIAG_CMD_JMX_GET_ATTRS` via ManagementFactory.getPlatformMBeanServer(), decomposes CompositeData into `attr.subkey` pairs
- GC notification API (Java 7+) with polling fallback (Java 6)
- CPU/OS metrics via com.sun.management reflection (graceful degradation)
- CPU Usage wire format: fixed-point i64 (value * 1000), NOT IEEE double — must match C agent encoding
- Limitations: no AsyncGetCallTrace (uses dumpAllThreads fallback), no breakpoints, no field watch, no native memory tracking, no per-socket byte counters (no NetworkCollector)

### Collector (Java) - TCP Client
- Package: `it.denzosoft.jvmmonitor`. Version: 1.3.0 — single source `it.denzosoft.jvmmonitor.Version` (keep in sync with pom.xml)
- Source compatibility: Java 1.6 (no diamond, no lambda, no try-with-resources)
- Zero external runtime dependencies
- Includes DenzoSOFT Java Decompiler sources (`it.denzosoft.javadecompiler`, 139 files)
- Entry point: `it.denzosoft.jvmmonitor.Main`
- Production hardening: EventMessage bounds checking on all reads, LRU caches (methodNameCache 10K, latestThreads 5K, openConnections 1K, DecompilerBridge 100), all getValueAt() bounds-guarded, resource leak fixes (CsvExporter, SettingsPanel try/finally), division by zero guards in analysis rules
- Background refresh: all panels update data in background via updateData(), charts/tables always current

### GUI Tabs (17)
Dashboard, Memory, GC Analysis, Threads, Exceptions, Network, Integration, Messaging, Locks, CPU Usage, CPU Profiler, Instrumentation, System, Debugger, Tools (16 sub-tabs), JMX Browser, Settings (4 sub-tabs: Connection, GUI & Instrumentation, Alarm Thresholds, Import/Export)
- Toolbar: Connect, Attach, Disconnect, **Demo Agent** (green button — launches in-process DemoAgent on free port and auto-connects), Refresh
- Dashboard: 6 real-time mini-charts (Thread States, CPU Usage, Allocation Rate, Disk I/O, Network seg/s, Heap) + summary bar + alarms. All charts auto-populate regardless of module settings.
- Dashboard Network chart uses aggregate TCP inSegs/outSegs deltas (not per-socket bytes, which /proc/self/net/tcp does not expose)
- JMX Browser: top-level tab (not sub-tab of Tools). Loaded on-demand via Refresh button. JTree grouped by domain, click MBean → loads attributes, CompositeData auto-expanded into sub-branches. Memory/CPU charts are independent of JMX browser.
- Module activation bars: panels requiring on-demand modules (Exceptions, Locks, Network) show yellow bar with "Enable" button; turns green with "Disable" when data arrives
- Background refresh: all panels update data via updateData() in background, not just the visible one
- Attach dialog: ComboBox to choose agent type (Java Agent portable/recommended, Native Agent, Custom with file browser), shows found/not found status, detects if agent already running on port
- Instrumentation: parameter capture checkbox ("Capture params & return values") with max value length field; applies also to SQL string truncation
- Instrumentation sub-tabs: Traces (last 200 completed, descriptor + Alloc/Exc/SQL columns), Running (in-progress), Method Profiler (aggregated by descriptor), JDBC Monitor (3 sub-tabs), HTTP Profiler, Disk I/O, Socket I/O, All Events
- Trace Analysis dialog (double-click a trace): 5 tabs — Call Tree (TreeTable with inner time, CPU, alloc, blocked, waited, % bar), Aggregation, SQL, Exceptions, HTTP (Parameters + Headers sub-tabs). Export JSON + Save Report buttons.
- Trace descriptor: shows URL for HTTP/controllers, job class for schedulers, SQL for JDBC, JMS class for messaging — not class.method
- CPU Usage: dashed average lines, CPU Breakdown chart with top-5 OS processes (replaces "Other")
- System Resources: Top Process CPU chart with 5-minute history

### CLI Commands (30+)
Full feature parity with GUI: status, memory, gc, threads, cpu, exceptions, network, locks, queues, integration, processes, os, jit, classloaders, nativemem, safepoints, histogram, profiler, instrument, diagnose, alarms, threshold, save, load, export, watch, enable, disable, modules, detach, settings (show|set|save|load)

### Key Packages
- `gui/` — Swing panels (16 main + sub-tabs, including Settings with 4 sub-tabs)
- `gui/chart/` — TimeSeriesChart, StackedAreaChart, BarChart, SparklinePanel, FlameGraph, TraceTreeTable, AlignedCellRenderer, CsvExporter, ClassNameFormatter
- `model/` — 20+ data model classes
- `storage/` — EventStore interface + InMemoryEventStore (circular buffers)
- `analysis/` — CpuProfileAggregator, HeapAnalyzer, DiagnosisEngine + 11 rules, AlarmThresholds (configurable)
  - Diagnostic rules: GcPressure, HeapGrowth, ThreadContention, ExceptionRate, ClassloaderLeak, SafepointPause, CpuSaturation, ConnectionLeak, ResponseDegradation, **GcTuning** (Full GC storm, System.gc(), promotion pressure, GC CPU, heap saturation), **JvmFlags** (-Xmx/-Xms analysis, HeapDumpOnOOM, MaxMetaspaceSize, deprecated GC, JDWP, compressed oops, ExitOnOutOfMemoryError)
- `debug/` — DecompilerBridge (wraps DenzoSOFT decompiler)
- `net/` — AgentConnection (protocol handler), AttachHelper
- `protocol/` — ProtocolConstants, MessageType, ProtocolDecoder/Encoder, EventMessage
- `demo/` — DemoAgent, DemoSession, DemoSwingSession
- `cli/` — CliMain

### Data Flow
```
JVM (JVMTI) → Agent modules → ring_buffer → TCP → Collector (ProtocolDecoder) → EventStore → CLI/GUI/DiagnosisEngine
```

### Build Outputs
```
dist/
  linux/jvmmonitor.so       # ~114 KB (native agent, Linux x86_64)
  windows/jvmmonitor.dll    # ~435 KB (native agent, Windows x86_64)
  jvmmonitor-agent.jar      # ~944 KB (Java agent, any platform, includes Javassist)
  jvmmonitor.jar            # ~1073 KB (collector, includes decompiler)
```

### Demo Mode
```bash
java -cp dist/jvmmonitor.jar it.denzosoft.jvmmonitor.demo.DemoSession [durationSec] [refreshSec]
java -cp dist/jvmmonitor.jar it.denzosoft.jvmmonitor.demo.DemoSwingSession [screenshotDir]
java -cp dist/jvmmonitor.jar it.denzosoft.jvmmonitor.demo.DemoAgent [port]
```
Or use the **"Demo Agent"** button in the Swing GUI toolbar for one-click in-process demo.

## Code Style

- **All code, comments, Javadoc, documentation, and string literals must be in English.** No other languages.
- **Java 1.6 source compatibility**: No diamond `<>`, no lambda, no try-with-resources, no String switch, no multi-catch.
- **Numbers right-aligned, text left-aligned** in all tables (use `AlignedCellRenderer`).
- **All charts must have tooltips** showing values on hover, time labels on X axis, gradient fills.
- **Zero dependencies**: only JDK classes at runtime. JUnit 4 for tests.
- **Thread safety**: store methods are synchronized. GUI refresh wrapped in safeRefresh(). Volatile for snapshot-only fields.
- **Error handling**: all panel refresh() must be exception-safe. Log errors to stderr with `[JVMMonitor]` prefix.
