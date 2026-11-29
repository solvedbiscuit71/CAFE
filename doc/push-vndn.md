# Push-VNDN comparison mode

## Claim boundary

`push-vndn` means producer-initiated Data; it is not a one-hop mode. This implementation is a beacon-gated vehicle-relay adaptation, not a reproduction of a specific paper's RSU-destination forwarding experiment. The comparison target set is every active vehicle inside the alert's ZoR at send time, excluding the producer. RSUs are passive receivers and caches: they install beacon state and cache accepted Data, but never relay or count as targets.

## Names and metadata

Alert Data names have the form `/alert/emergency/veh/<source>/<seq>/<version=creationNs>/<ZoR>`. Their beacon Interest name is `/alert/push-vndn/beacon/<alert-name>`.

LP `SenderType` and `SenderPosition` tags accompany beacons and Data. `HopCountTag` counts Data links; the link service initializes and increments it per link. Beacon Interests use NDN `HopLimit`, decremented by the incoming Interest pipeline before relay logic.

## Faces

Push mode creates one `MULTICAST_V2X` face with `ALLOW_ALL` filtering per active vehicle and RSU. It does not split vehicle faces into V2V/V2I and does not enable Hello. The wired RSU graph remains available to other modes but push forwarding does not use it.

## Producer

A vehicle's local Data injection inserts the alert name into its alert store, sends one beacon over its V2X face, and schedules the Data after `pushDataLeadTimeMs`. Consumers do not request the Data as part of this protocol.

## Beacon phase

A received beacon is deduplicated by its beacon name and installs a synthetic exact-name PIT entry with an expiring out-record toward the ingress face. This state gates acceptance of the matching Data. A delayed beacon cannot re-arm state after that Data has already been accepted.

Only vehicles relay beacons. A vehicle inside the ZoR relays. An outside vehicle relays only if the sender is also outside, both positions are finite, and the vehicle is strictly closer to the ZoR boundary than the sender. RSUs install state and stop. Relays keep the already-decremented HopLimit and add their own sender position/type metadata. Beacons do not use the FIB and do not create an unsolicited-Data relay path.

## Data phase

Incoming Data is accepted only with an unexpired exact-name PIT out-record created by the matching beacon on the same ingress face. Data with a future creation time, age at least 10 seconds, or a present hop count greater than 16 is rejected. Duplicates are suppressed; a duplicate cancels a pending relay when one is registered.

Only vehicles inside the ZoR receive local application delivery. Vehicle relay eligibility uses the beacon rule: inside vehicles relay; outside vehicles relay only when the sender is outside and the local node is strictly closer to the ZoR boundary. RSUs never relay. Eligible Data relays use the deterministic distance delay

```text
0.25 + 0.75 * clamp(1 - d / 50, 0, 1) milliseconds
```

where `d` is the distance from the previous sender. There is no random jitter; the Wi-Fi MAC supplies contention and backoff. RSUs and outside relays cache accepted Data. Push does not use the geocast `FloodAlert` or `DeferredOutgoingAlert` path.

## Protocol constants

| Constant | Value |
|---|---:|
| `pushBeaconHopLimit` | 16 |
| `pushBeaconLifetimeMs` | 100 ms |
| `pushDataLeadTimeMs` | 5 ms |
| `pushDataMaxAgeMs` | 10000 ms |
| `pushDataMaxHopCount` | 16 |
| `pushRelayBaseDelayMs` | 0.25 ms |
| `pushRelayDistanceDelayMs` | 0.75 ms |

## Comparison trace and metrics

The comparison trace records `send`, `target`, `recv`, `rx`, `tx_data_wifi`, `tx_beacon_wifi`, `tx_data_wired`, and `tx_hello_wifi` events. `rsu_active` rows record the active RSU IDs for the run; `in` and `dup` rows are diagnostics, not delivery-score inputs.

- `target` rows are emitted at send time for active vehicles inside the ZoR, excluding the source.
- A `recv` row contributes only when it is for a target and occurs within 100 ms of its matching `send`. Later `recv` rows remain in the trace but do not affect PDR, PSR, delay, or failure.
- PDR is distinct target receipts per alert divided by target-set size, averaged across alerts with at least one target.
- PSR uses the same target denominator and alert averaging, counting only target receipts within 10 ms.
- Delay is the per-alert mean over distinct delivered targets, averaged over alerts with at least one delivery. It is neither pooled across targets nor zero-filled for alerts without delivery.
- Duplicate percentage is repeated `rx` events for the same `(node, alert)` divided by all `rx` events.
- Failure is scored alerts with zero target receipts divided by scored alerts. Alerts with an empty target set are excluded from PDR, PSR, delay, and failure, but remain included in `generated_alerts`.
- `tx_*` packet and byte totals count every transmission, including beacon and Data relays; reports normalize these totals by generated alerts.

## Interpretation caveats

Beacon-first is a hard gate: a vehicle that receives Data before its matching beacon rejects the Data. There is no retransmission or reliability mechanism. The 10 ms PSR threshold systematically penalizes far multihop targets even when PDR is high. Duplicate rate and beacon transmission counts can rise with density as more vehicles relay. The published Push-VNDN discussion of flooding, loops, and delay is consistent with these metrics; this code's relay adaptation and target definition remain distinct from RSU-destination experiments.

## Code map

- `Forwarder::OnIncomingPushBeacon`, `Forwarder::HandlePushAlert`, and `Forwarder::DeferredPushData`: `src/ndnSIM/NFD/daemon/fw/caf-forwarder.cpp`
- `PushBeaconPrefix` and push constants: `src/ndnSIM/model/caf-alert-names.hpp`
- V2X face creation: `src/ndnSIM/helper/ndn-stack-helper.cpp`
- Comparison trace events: `scratch/alert-trace-compare.h`
- Trace validation and metric calculations: `scripts/get_results-compare.py`
- Two-hop protocol fixture: `scratch/scene-compare-test.cc`
