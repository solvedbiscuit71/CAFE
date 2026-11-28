# CAFE repository guide

This file maps the CAF-specific implementation, packet path, simulation configuration, and checked-in scripts. The checkout is an ns-3 fork with ndnSIM, NFD, and ndn-cxx sources under `src/ndnSIM/`. Follow the source when behavior differs from this guide; `README.md` is the build/dependency entry point.

## CAF-specific source map

| File | Responsibility |
| --- | --- |
| [caf-zor.hpp](src/ndnSIM/model/caf-zor.hpp), [caf-zor.cpp](src/ndnSIM/model/caf-zor.cpp) | Define and implement `ZoR`, `NeighborZoR`, `CircleZoR`, `PolygonZoR`, and `CompositeZoR`. Supply geometry predicates, overlap checks, boundary distance, and byte serialization. `NeighborZoR` is a one-hop forwarding scope, not a geographic shape. |
| [caf-context.hpp](src/ndnSIM/model/caf-context.hpp), [caf-context.cpp](src/ndnSIM/model/caf-context.cpp) | Per-node `Context`: node type/status, face-ID-to-role mapping, transmit-radius/rate model values, recent-RSU flag, duplicate `AlertStore`, and pending-event `DeferredRegistry`. Also defines the process-wide alert forwarding mode, `NodeTypeHeader`, multicast MAC groups, and process-shared wired graph/RSU-position maps. |
| [caf-routing.hpp](src/ndnSIM/model/caf-routing.hpp), [caf-routing.cpp](src/ndnSIM/model/caf-routing.cpp) | Wired graph types, `ComputeDestinationNodes` target selection, and `Mira` shortest-path/first-egress grouping. The graph is built by point-to-point face setup; it is not a dynamic routing protocol. |
| [caf-stack-helper.hpp](src/ndnSIM/helper/caf-stack-helper.hpp), [caf-stack-helper.cpp](src/ndnSIM/helper/caf-stack-helper.cpp) | Wraps ndnSIM stack installation with CAF context-aware setup. Skips inactive nodes, records RSU positions, and optionally installs RSU Hello producers and vehicle Hello consumers. Defaults: Hello interval 400 ms, phase shift 180 degrees. |
| [caf-forwarder.cpp](src/ndnSIM/NFD/daemon/fw/caf-forwarder.cpp) | CAF alert dispatch and role-specific forwarding: incoming/outgoing alert hooks, vehicle geographic relay and deferral, and RSU destination routing. |

Adjacent implementation files that complete the path:

- [forwarder.cpp](src/ndnSIM/NFD/daemon/fw/forwarder.cpp): identifies `/alert` Data and Interests. The normal Interest path creates/updates PIT state for `/alert` but suppresses sending those Interests to other faces. Incoming `/alert` Data calls the CAF handler before ordinary PIT matching.
- [ndn-stack-helper.cpp](src/ndnSIM/helper/ndn-stack-helper.cpp): creates NDN faces from ns-3 devices. A vehicle Wi-Fi device gets a V2V face filtered to same-role peers and a V2I face filtered to different-role peers; an RSU gets a V2I face. Each uses a distinct multicast destination on the same Wi-Fi device. Point-to-point devices create paired wired faces and add unit-cost edges to the shared CAF graph.
- [ndn-wifi-net-device-transport.cpp](src/ndnSIM/model/ndn-wifi-net-device-transport.cpp): wraps NDN frames in ns-3 packets, adds the sender's `NodeTypeHeader`, filters on the logical face's multicast destination and sender role, and hands accepted frames back to NFD.
- [fields.hpp](src/ndnSIM/ndn-cxx/ndn-cxx/lp/fields.hpp), [generic-link-service.cpp](src/ndnSIM/NFD/daemon/face/generic-link-service.cpp): LP fields/tags for sender type, sender position, and RSU destination-node subsets.
- [name.hpp](src/ndnSIM/ndn-cxx/ndn-cxx/name.hpp), [name-component.cpp](src/ndnSIM/ndn-cxx/ndn-cxx/name-component.cpp): `appendZoR`, ZoR component encoding, recognition, and conversion back to `ns3::caf::ZoR`.
- [alert-producer.cpp](src/ndnSIM/apps/alert-producer.cpp), [random-alert-producer.cpp](src/ndnSIM/apps/random-alert-producer.cpp): base alert Data injection/signature encoding and the randomized alert application.
- [alert-consumer.cpp](src/ndnSIM/apps/alert-consumer.cpp): prefix subscription and receipt callback. [hello-producer.cpp](src/ndnSIM/apps/hello-producer.cpp) and [hello-consumer.cpp](src/ndnSIM/apps/hello-consumer.cpp) implement RSU discovery messages and vehicle-side availability state.

## Alert data flow

1. **Producer constructs Data.** `RandomAlertProducer` starts by scheduling `SendAlert`; each attempt emits with the configured probability threshold. `AlertSupplier` builds a name from its prefix, an increasing sequence number, and a typed ZoR component (or `NeighborZoR` when none was supplied), then attaches virtual payload and freshness. In `scene.cc`, the configured prefix is `/alert/emergency/veh/<ns3-node-id>`, payload is 64 bytes, interval is zero (one attempt), and default threshold is 0.5. The producer logs `vehCount`/`rsuCount` for geographic alerts.
2. **Application face injects Data.** `AlertProducer::doSend` adds the simulator's type-255 signature encoding, wire-encodes the packet, and injects it into NFD through the app link. This is not producer authentication or signature verification.
3. **NFD separates alert control from normal NDN.** For any Data name under `/alert`, `Forwarder::onIncomingData` invokes `OnIncomingAlert` before looking for PIT matches. The handler's boolean means “relevant for this node's local Data/PIT processing”; forwarding may already have occurred even if it returns false. Ordinary non-alert Interests/Data retain the regular strategy/PIT path.
4. **CAF reads the ZoR and node context.** `OnIncomingAlert` deserializes the ZoR from the name, gets the current ns-3 node/context, and dispatches by node type. For a neighbor-scope Data, a local-face injection fans out to non-local faces; a copy received on a non-local face is not relayed again.
5. **Vehicle relay uses position and hop metadata.** Local injection has no sender-position tag: it sends immediately to V2I if Hello has marked an RSU available, otherwise to V2V, inserts the name into its alert store, and returns whether the producer is inside the ZoR. A received geographic alert uses sender type/position tags. Outside the ZoR, a node rejects a relay if the sender is inside or strictly closer to the ZoR boundary; equal boundary distance is allowed. Otherwise it computes `Tmax = wireBits / txRate + txRadius / c + 2 ms` and defers by `2 * Tmax * clamp(1 - previousHopDistance / txRadius, 0, 1)`. The factor of two models the code's round-trip contention window; there is no separate random jitter. The egress is V2I when the vehicle has recent RSU availability and the ingress/sender conditions permit it; otherwise it uses V2V. A duplicate can cancel a pending timer when the new sender offers progress (outside) or is farther from the first sender than the local node (inside). `AlertStore` and `DeferredRegistry` are per-node and keyed by Data name. Duplicate tests do not refresh the alert-store recency; insert/update does.
6. **RSUs route across the wired component.** An RSU suppresses duplicate names. If no destination-node tag arrived, it selects every reachable RSU whose transmission-radius disk overlaps the ZoR; if none overlap, it selects the nearest reachable RSU. `Mira` runs shortest paths and groups remaining destination IDs by the first wired face. An RSU that is itself selected sends over V2I and removes its ID; wired copies carry the destination subset for that egress. Vehicle reinjection into an RSU clears stale destination metadata before target selection. RSU local relevance is based on whether its current position is inside the ZoR.
7. **Receiver subscription and delivery.** `AlertConsumer` expresses a prefix Interest (default `CanBePrefix=true`) and inserts it into the local PIT. `/alert` Interests are not network-forwarded. On matched Data, the consumer logs receipt and immediately re-expresses; its timeout also re-expresses by default. CAF's return value decides whether alert Data can continue through local PIT satisfaction.


### Runtime behavior and model assumptions

Geometry details that affect forwarding: composite regions behave as a union for `contains` and overlap checks; `coveredBy(point, radius)` tests whether the radius overlaps a shape, not whether it fully encloses it. `distanceToBoundary` is not a uniform signed distance: circles return zero inside, polygons measure distance to an edge, and composites take the minimum component distance. Do not reinterpret those values as signed inside/outside distances.

Discovery defaults in `caf::StackHelper`: a 400 ms RSU Hello interval, even-ID RSUs start at the configured time, odd-ID RSUs start 200 ms later (180-degree phase by default), and vehicle Hello Interests live for interval + 10 ms (410 ms at defaults). A Hello sets one `Context::IsRsuAvailable()` bit; receipt from any RSU sets it, timeout clears it. It is neither an RSU neighbor table nor evidence that a wired route/backbone is healthy.

At alert generation time, `countInside` counts active nodes with mobility models whose positions are inside the ZoR, including the producer when it is inside; it does not use the stored trace lifetime to decide eligibility. The producer's `vehCount` is therefore a position snapshot used by the parser, not a trace-derived set of vehicles expected to receive an alert.

Radio/model parameters to distinguish: `scratch-utils.h` configures 802.11p ad-hoc Wi-Fi with `OfdmRate6Mbps` for `DataMode` and `ControlMode`, while group transmissions can use the separate non-unicast rate setting. The default Yans helper uses its default log-distance channel model; this scenario does not set a PHY transmit-power override (ns-3 default is 16.0206 dBm). `caf-context.hpp`'s 50 m radius and 3 Mbps rate are forwarding-model inputs for scope/timer calculations, not a physical Wi-Fi range limit or the configured Wi-Fi mode. The wired point-to-point device rate is 100 Mbps.

Mode interpretation for `scripts/scene.py`: `v2v` leaves Hello off but RSUs are still present; `v2i` enables Hello but does not disable V2V fallback; `hybrid` enables Hello and deactivates only the center RSU at setup. The center partition is static setup state, not runtime link-failure detection. `--forwarding=geocast|broadcast` selects the alert forwarding mode at runtime (default `geocast`). `broadcast` disables the outside-ZoR progress drop, duplicate-based relay cancellation, and deferral, while keeping duplicate suppression and ZoR-gated local delivery; the runner includes Hello-off broadcast cases. `tools/run` is diagnostic logging, not a separate scenario mode.

## Simulation setup

### Main scenario: `scratch/scene.cc`

- Reads SUMO-exported `trace/scene-<mode>.tcl` for vehicle mobility. `scratch/scratch-utils.h` parses node lifetimes from the ns-2 trace and installs `Ns2MobilityHelper` models. RSUs use constant-position mobility.
- Creates one center RSU and four RSUs on each cardinal arm. The arm spacing is `sqrt(4*50^2 - 21^2)` metres; placement extends to just under 400 m. Each arm is a point-to-point RSU chain, and the center is linked to the innermost RSU on each arm unless `--disableRsu` is set.
- Loads vehicles plus RSUs onto 802.11p ad-hoc Wi-Fi using the default Yans channel helper. `SetupWifiNetDevice` sets data/control modes to `OfdmRate6Mbps`; this is not a physical range cap. Active devices receive an NDN/CAF stack. Wired links default to 100 Mbps in `SetDefaultP2PConfig`.
- Every vehicle gets an `AlertConsumer` for `/alert/emergency/veh`, starting at `startTime` with 120-second Interest lifetime. `--enableHello` also installs RSU Hello producers and vehicle Hello consumers. `--disableRsu` marks only the center RSU inactive and omits its center-to-arm wired links; the peripheral RSUs stay enabled.
- Alert ZoR is a composite: circle centered at `(0,0)` with radius 50 m, plus horizontal and vertical rectangles extending to ±200 m and ±10 m across. Eligible vehicles are scheduled for an alert attempt after trace entry + 30 s + a uniform offset; the default probability is 0.5.
- CLI options: `--startTime` (initialized 60 s), `--stopTime` (initialized 120 s; help text currently says 90 s), `--mode=low|medium|high`, `--forwarding=geocast|broadcast` (default `geocast`), `--enableHello`, `--disableRsu`, and `--threshold` (default 0.5).

**Important indexing hazard in current `scene.cc`:** the mobility parser's node IDs are used with `vehicleNodes.Get(nodeId + numRsu)`, although `Get` indexes the vehicle-only container. This can select the wrong vehicle or access out of range; the subsequent null check cannot protect an invalid `Get`. Treat scenario runs as suspect until this indexing is resolved in the source.

### SUMO input and trace chain

- Network: [sumo/scene.net.xml](sumo/scene.net.xml) describes the four-arm roundabout and arterial arms ending 500 m from the origin; arterial lane speed is configured to 13.89 m/s. Density route files and configs are under [sumo/scene-low](sumo/scene-low), [sumo/scene-medium](sumo/scene-medium), and [sumo/scene-high](sumo/scene-high). Each currently defines 24 flows (four approaches × three movements × two lanes) with per-flow probabilities 0.035/0.05/0.1 for low/medium/high. A route-file probability applies to each defined flow, not to the total network.
- `tools/exportTrace <scene-name>` enters `sumo/<scene-name>`, runs `sumo -c <scene-name>.sumocfg` to create FCD output, invokes the SUMO `traceExporter.py` to create an ns-2 mobility trace, then moves that trace into root `trace/`. Set `TRACE_EXPORTER` to SUMO's `tools/traceExporter.py`, ensure `sumo` is on `PATH`, and create `trace/` first.
- Trace data determines the vehicle count and mobility/lifetime scheduling. A changed SUMO config, route file, trace, RNG seed/run, or scenario option is a changed simulation input; keep its logs separate.

### Other scratch targets

- [scratch/geo-sim.cc](scratch/geo-sim.cc): geographic alert forwarding example.
- [scratch/mira-sim.cc](scratch/mira-sim.cc): wired RSU routing example.
- [scratch/healing-sim.cc](scratch/healing-sim.cc): Hello and partial-network example.
- [scratch/scratch.cc](scratch/scratch.cc): additional basic CAF scenario; [scratch/scene1.cc](scratch/scene1.cc) is a road/RSU placement visualization. `scene1.cc` supports one-side, both-side, and median placement calculations with road-width, radius, and offset inputs; `scene.cc` uses median spacing only.
- [scratch/test/main.cc](scratch/test/main.cc), [scratch/test/zor-test.cc](scratch/test/zor-test.cc), [scratch/test/mira-test.cc](scratch/test/mira-test.cc): print-based ZoR/MIRA demos, not assertion-based tests. Scratch sources are registered as runnable Waf programs by the root [wscript](wscript).

## Existing scripts and outputs

| Script | Purpose and expected inputs/outputs |
| --- | --- |
| [scripts/scene.py](scripts/scene.py) | Batch driver. Exports all three `scene-{low,medium,high}` traces, then runs twelve `scene` cases with `--RngRun=47`, `--startTime=60`, and `--stopTime=120`. Writes three `broadcast-*` logs (Hello off), plus `v2v-*` (Hello off), `v2i-*` (Hello on), and `hybrid-*` (Hello on plus center RSU disabled) logs. |
| [tools/exportTrace](tools/exportTrace) | Runs SUMO and exports FCD XML to a trace in `trace/`; needs `TRACE_EXPORTER`, `sumo`, matching `sumo/<scene>` files, and an existing `trace/` directory. |
| [tools/sim](tools/sim) | Runs one Waf program with `NS_LOG` enabled for `caf.Forwarder`, `ndn.AlertConsumer`, and `ndn.RandomAlertProducer`; redirects stderr to the requested log path. Example: `./tools/sim 'scene --RngRun=47 --startTime=60 --stopTime=120 --mode=low --enableHello' log/v2i-low.log`. |
| [tools/run](tools/run) | More verbose diagnostic run; enables CAF, NDN, Wi-Fi, and PHY log components and writes stderr to `export.log`. |
| [tools/log](tools/log) | Filters `export.log` by short component aliases and writes/prints selected lines to `extract.log`. Aliases are declared in the script. |
| [scripts/get_results.py](scripts/get_results.py) | Reads every file under root `log/` and writes `results.csv`. Regexes depend on producer/consumer and CAF log names and formats. It reports PDR/PSR-like delivery, delay, duplicate and failure metrics; it expects non-empty per-alert samples for its mean/confidence-interval calculations. |
| [data/generate_table4.py](data/generate_table4.py) | Archived-log parser counterpart. Run from `data/`; reads `data/log/` relative to that directory and writes `table4.csv`. Requires SciPy. It does not run SUMO or the simulator. |
| [scripts/get_pvalue.py](scripts/get_pvalue.py) | Converts probability `x` to per-event probability `1-(1-x)^(1/12)` by default; `-i` applies the inverse `1-(1-x)^12`. |

The log parsers are coupled to exact log component names, levels, message strings, and fields. Update their patterns if changing those source logs, and interpret results using the parser implementation rather than assumed metric semantics.

Parser semantics to preserve when changing or comparing outputs:

- Each producer `Send alert` log line starts an alert record and supplies the send-time `vehCount` denominator. First consumer receipt per node/name counts once; PDR is distinct receipts / `vehCount`, capped at 100%. PDR and PSR aggregate only alerts with at least one consumer receipt.
- PSR counts first receipts with delay ≤10 ms over the same denominator. An alert with at least one late receipt remains in the aggregate with PSR zero.
- Per-alert delay is the mean over distinct logged receivers; the aggregate gives each alert equal weight and inserts zero delay for alerts with no receiver. It is not a pooled packet mean.
- Failure rate is alerts with no parsed consumer receipt / parsed producer alerts. The parser does not independently check receiver coordinates.
- Duplicate rate counts only the vehicle-handler log text `decision=drop because duplicate alert` divided by matching incoming emergency-alert handler lines. The denominator may include local injections and RSU processing, while the numerator excludes RSU duplicate drops and pending-relay duplicate handling.
- Confidence margins use a Student-t interval over the parser's per-alert samples within the supplied logs, not across independent simulator runs. The parsers assume enough samples for mean and sample-standard-deviation calculations and can fail or produce misleading output when expected log lines are absent or formats change.

The checked-in files in `data/log/` and root `log/` are inputs/output artifacts, not proof that the current source and simulation inputs generated them. Keep a fresh run's source revision, trace, options, and logs together.

## Build and narrow checks

### Python scripts

Run Python scripts with the repository virtual environment at `.venv/bin/python`, not the global Python interpreter. If it does not exist, create it and install the current Python dependency (SciPy):

```sh
python3 -m venv .venv
.venv/bin/python -m pip install scipy
```

Then invoke scripts as `.venv/bin/python scripts/<script>.py`. Add any future Python dependencies to the virtual environment before running scripts that require them.

From the repository root, follow [README.md](README.md) for dependencies, then configure/build with:

```sh
CXXFLAGS="-std=c++17" ./waf configure --disable-python --disable-examples
./waf
```

Create `trace/` and `log/` before running trace export or `scripts/scene.py`. Run a single case with `tools/sim` before using the twelve-case batch. For focused paths, Waf targets include `geo-sim`, `mira-sim`, `healing-sim`, and `test` (the latter runs print-based demos). Prefer the narrow target or parser relevant to a change; do not infer fresh simulator behavior from archived logs alone.

When changing forwarding, trace the complete route through application injection, NFD's `/alert` branch, `Context`, logical face transport, LP metadata, receiver PIT/local delivery, and logs. When changing a simulation, keep topology, trace, timing, RNG, mode flags, and output filenames explicit.
