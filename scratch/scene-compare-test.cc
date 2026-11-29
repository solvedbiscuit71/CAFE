#include "apps/alert-consumer.hpp"
#include "apps/random-alert-producer.hpp"
#include "helper/ndn-app-helper.hpp"
#include "helper/caf-stack-helper.hpp"
#include "ndn-cxx/lp/sender-position-tag.hpp"
#include "model/caf-alert-names.hpp"
#include "model/caf-context.hpp"
#include "model/caf-zor.hpp"
#include "model/ndn-l3-protocol.hpp"
#include "NFD/daemon/face/face.hpp"
#include "NFD/daemon/fw/forwarder.hpp"
#include "ns3/core-module.h"
#include "ns3/mobility-module.h"
#include "ns3/network-module.h"
#include "ns3/wifi-module.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

namespace ns3 {
namespace ndn {

class ComparisonAlertConsumer : public AlertConsumer
{
public:
  static TypeId GetTypeId()
  {
    static TypeId tid = TypeId("ns3::ndn::ComparisonAlertConsumer")
      .SetParent<AlertConsumer>()
      .SetGroupName("Caf")
      .AddConstructor<ComparisonAlertConsumer>();
    return tid;
  }

protected:
  void doReceive(std::shared_ptr<const ::ndn::Data> data) override;
};

NS_OBJECT_ENSURE_REGISTERED(ComparisonAlertConsumer);

} // namespace ndn
} // namespace ns3

namespace ns3 {
namespace {

using NameCounts = std::map<std::string, uint32_t>;
using NodeNameCounts = std::map<uint32_t, NameCounts>;

struct TraceCounts
{
  NodeNameCounts outBeacons;
  NodeNameCounts inBeacons;
  NodeNameCounts outData;
  NodeNameCounts inData;
};

static TraceCounts g_traceCounts;
static NodeNameCounts g_receipts;
static std::vector<::ndn::Name> g_producedNames;
static std::vector<::ndn::Name> g_probeNames;
static std::shared_ptr<nfd::Face> g_sourceWirelessFace;
static std::shared_ptr<caf::ZoR> g_scope;
static Ptr<Node> g_source;
static Ptr<Node> g_relay;
static Ptr<Node> g_receiver;
static Ptr<Node> g_outOfScope;
static Ptr<Node> g_rsu;
static bool g_isPush = false;

std::string
keyOf(const ::ndn::Name& name)
{
  return name.toUri();
}

uint32_t
countFor(const NodeNameCounts& counts, uint32_t nodeId, const ::ndn::Name& name)
{
  const auto node = counts.find(nodeId);
  if (node == counts.end()) {
    return 0;
  }
  const auto packet = node->second.find(keyOf(name));
  return packet == node->second.end() ? 0 : packet->second;
}

void
TraceOutInterest(uint32_t nodeId, const ::ndn::Interest& interest, const nfd::Face&)
{
  if (caf::PushBeaconPrefix().isPrefixOf(interest.getName())) {
    ++g_traceCounts.outBeacons[nodeId][keyOf(interest.getName())];
  }
}

void
TraceInInterest(uint32_t nodeId, const ::ndn::Interest& interest, const nfd::Face&)
{
  if (caf::PushBeaconPrefix().isPrefixOf(interest.getName())) {
    ++g_traceCounts.inBeacons[nodeId][keyOf(interest.getName())];
  }
}

void
TraceOutData(uint32_t nodeId, const ::ndn::Data& data, const nfd::Face& face)
{
  if (face.getScope() != ::ndn::nfd::FACE_SCOPE_NON_LOCAL) {
    return;
  }
  if (caf::EmergencyAlertPrefix().isPrefixOf(data.getName())) {
    ++g_traceCounts.outData[nodeId][keyOf(data.getName())];
  }
}

void
TraceInData(uint32_t nodeId, const ::ndn::Data& data, const nfd::Face& face)
{
  if (face.getScope() != ::ndn::nfd::FACE_SCOPE_NON_LOCAL) {
    return;
  }
  if (caf::EmergencyAlertPrefix().isPrefixOf(data.getName())) {
    ++g_traceCounts.inData[nodeId][keyOf(data.getName())];
  }
}

void
RecordProduced(Ptr<ndn::App>, std::shared_ptr<const ::ndn::Data> data, uint32_t)
{
  g_producedNames.push_back(data->getName());
  if (!g_isPush && g_producedNames.size() == 2) {
    // Deliver a real duplicate while the relay's DCN timer is still pending.
    Simulator::Schedule(MilliSeconds(1), [data] {
      g_sourceWirelessFace->sendData(*data);
    });
  }
}

::ndn::Name
MakeAlertName(uint32_t sourceId, uint64_t sequence, uint64_t creationNs)
{
  ::ndn::Name name = caf::EmergencyAlertPrefix();
  name.appendNumber(sourceId);
  name.appendSequenceNumber(sequence);
  name.appendVersion(creationNs);
  name.appendZoR(*g_scope);
  return name;
}

std::shared_ptr<::ndn::Data>
MakeAlertData(const ::ndn::Name& name)
{
  auto data = std::make_shared<::ndn::Data>();
  data->setName(name);
  data->setFreshnessPeriod(::ndn::time::seconds(10));
  data->setContent(std::make_shared<::ndn::Buffer>(1));
  data->setSignatureInfo(::ndn::SignatureInfo(
    static_cast<::ndn::tlv::SignatureTypeValue>(255)));
  ::ndn::EncodingEstimator estimator;
  ::ndn::EncodingBuffer signature(estimator.appendVarNumber(0), 0);
  signature.appendVarNumber(0);
  data->setSignatureValue(signature.getBuffer());
  data->setTag(std::make_shared<ndn::lp::SenderPositionTag>(
    std::make_tuple(0.0, 0.0, 0.0)));
  data->wireEncode();
  return data;
}

void
SendBeacon(const ::ndn::Name& dataName)
{
  ::ndn::Name beaconName = caf::PushBeaconPrefix();
  beaconName.append(dataName);
  ::ndn::Interest beacon(beaconName);
  beacon.setCanBePrefix(false);
  beacon.setMustBeFresh(false);
  beacon.setInterestLifetime(::ndn::time::milliseconds(20));
  g_sourceWirelessFace->sendInterest(beacon);
}

void
SendData(const ::ndn::Name& dataName)
{
  g_sourceWirelessFace->sendData(*MakeAlertData(dataName));
}

void
ProbeDataAlone()
{
  const auto name = MakeAlertName(g_source->GetId(), 100, Simulator::Now().GetNanoSeconds());
  g_probeNames.push_back(name);
  SendData(name);
}

void
ProbeMismatchedData()
{
  const auto beaconName = MakeAlertName(g_source->GetId(), 101, Simulator::Now().GetNanoSeconds());
  const auto dataName = MakeAlertName(g_source->GetId(), 102, Simulator::Now().GetNanoSeconds());
  g_probeNames.push_back(dataName);
  SendBeacon(beaconName);
  Simulator::Schedule(MilliSeconds(1), &SendData, dataName);
}

void
ProbeExpiredBeacon()
{
  const auto dataName = MakeAlertName(g_source->GetId(), 103, Simulator::Now().GetNanoSeconds());
  g_probeNames.push_back(dataName);
  SendBeacon(dataName);
  Simulator::Schedule(MilliSeconds(25), &SendData, dataName);
}

bool
HasCachedData(Ptr<Node> node, const ::ndn::Name& name)
{
  auto l3 = ndn::L3Protocol::getL3Protocol(node);
  bool found = false;
  ::ndn::Interest interest(name);
  interest.setCanBePrefix(false);
  l3->getForwarder()->getCs().find(
    interest,
    [&found](const ::ndn::Interest&, const ::ndn::Data&) { found = true; },
    [&found](const ::ndn::Interest&) { found = false; });
  return found;
}

void
AssertCanonicalBenchmarkName(const ::ndn::Name& name)
{
  const auto& prefix = caf::EmergencyAlertPrefix();
  NS_ABORT_MSG_IF(!prefix.isPrefixOf(name) || name.size() != prefix.size() + 4,
                  "Producer did not emit the canonical benchmark alert name: " << name);
  NS_ABORT_MSG_IF(!name[prefix.size() + 1].isSequenceNumber() ||
                  !name[prefix.size() + 2].isVersion() ||
                  !name[prefix.size() + 3].isZoR(),
                  "Benchmark alert name has untyped sequence/version/ZoR components: " << name);
}

void
VerifyPush()
{
  NS_ABORT_MSG_IF(g_producedNames.size() != 1,
                  "Push-VNDN fixture expected one real producer Data packet");
  const auto& name = g_producedNames.front();
  AssertCanonicalBenchmarkName(name);

  const auto sourceId = g_source->GetId();
  const auto relayId = g_relay->GetId();
  const auto receiverId = g_receiver->GetId();
  const auto outOfScopeId = g_outOfScope->GetId();
  const auto rsuId = g_rsu->GetId();
  const auto dataKey = keyOf(name);
  ::ndn::Name beaconName = caf::PushBeaconPrefix();
  beaconName.append(name);

  NS_ABORT_MSG_IF(countFor(g_traceCounts.outBeacons, sourceId, beaconName) != 1,
                  "Push source must emit exactly one beacon for its Data");
  NS_ABORT_MSG_IF(countFor(g_traceCounts.outData, sourceId, name) != 1,
                  "Push source must emit exactly one Data transmission");
  for (uint32_t nodeId : {relayId, receiverId, outOfScopeId, rsuId}) {
    NS_ABORT_MSG_IF(countFor(g_traceCounts.outData, nodeId, name) != 0,
                    "Push Data must not be retransmitted by a receiver");
  }
  NS_ABORT_MSG_IF(countFor(g_traceCounts.inBeacons, relayId, beaconName) != 1 ||
                  countFor(g_traceCounts.inBeacons, rsuId, beaconName) != 1 ||
                  countFor(g_traceCounts.inBeacons, outOfScopeId, beaconName) != 1,
                  "One-hop Push beacon was not received exactly once by in-range nodes");
  NS_ABORT_MSG_IF(countFor(g_traceCounts.inBeacons, receiverId, beaconName) != 0,
                  "75 m receiver unexpectedly received the source beacon");
  NS_ABORT_MSG_IF(countFor(g_traceCounts.inData, relayId, name) != 1 ||
                  countFor(g_traceCounts.inData, rsuId, name) != 1 ||
                  countFor(g_traceCounts.inData, outOfScopeId, name) != 1 ||
                  countFor(g_traceCounts.inData, receiverId, name) != 0,
                  "Push Data did not remain one-hop within the 50 m radio range");
  NS_ABORT_MSG_IF(countFor(g_receipts, relayId, name) != 1 ||
                  countFor(g_receipts, receiverId, name) != 0 ||
                  countFor(g_receipts, outOfScopeId, name) != 0,
                  "Push alert application receipt does not match the scoped one-hop result");
  NS_ABORT_MSG_IF(countFor(g_traceCounts.outData, rsuId, name) != 0 ||
                  countFor(g_traceCounts.outBeacons, rsuId, beaconName) != 0,
                  "Passive Push RSU unexpectedly originated or relayed traffic");
  NS_ABORT_MSG_IF(!HasCachedData(g_rsu, name),
                  "Passive Push RSU did not cache the accepted one-hop Data");

  NS_ABORT_MSG_IF(g_probeNames.size() != 3, "Push negative-probe fixture did not run all probes");
  for (const auto& probeName : g_probeNames) {
    AssertCanonicalBenchmarkName(probeName);
    for (uint32_t nodeId : {relayId, receiverId, outOfScopeId, rsuId}) {
      NS_ABORT_MSG_IF(countFor(g_receipts, nodeId, probeName) != 0,
                      "A data-alone, mismatched-beacon, or expired-beacon probe was delivered");
      NS_ABORT_MSG_IF(countFor(g_traceCounts.outData, nodeId, probeName) != 0,
                      "A Push receiver retransmitted a rejected probe Data packet");
    }
    NS_ABORT_MSG_IF(HasCachedData(g_rsu, probeName),
                    "A rejected Push probe was incorrectly cached by the RSU");
  }
  NS_ABORT_MSG_IF(countFor(g_traceCounts.inData, relayId, g_probeNames[0]) != 1 ||
                  countFor(g_traceCounts.inData, relayId, g_probeNames[1]) != 1 ||
                  countFor(g_traceCounts.inData, relayId, g_probeNames[2]) != 1,
                  "Push negative probes did not reach the relay for rejection checks");
  NS_ABORT_MSG_IF(dataKey.empty(), "Unexpected empty Push alert name");
}

void
VerifyDcn()
{
  NS_ABORT_MSG_IF(g_producedNames.size() != 2,
                  "DCN fixture expected two real producer Data packets");
  const auto& deliveredName = g_producedNames[0];
  const auto& cancelledName = g_producedNames[1];
  const auto staleName = MakeAlertName(g_source->GetId(), 999, 0);
  AssertCanonicalBenchmarkName(deliveredName);
  AssertCanonicalBenchmarkName(cancelledName);
  AssertCanonicalBenchmarkName(staleName);

  const auto relayId = g_relay->GetId();
  const auto receiverId = g_receiver->GetId();
  const auto outOfScopeId = g_outOfScope->GetId();
  NS_ABORT_MSG_IF(countFor(g_traceCounts.inData, relayId, deliveredName) != 2 ||
                  countFor(g_traceCounts.outData, relayId, deliveredName) != 1 ||
                  countFor(g_traceCounts.inData, receiverId, deliveredName) != 1 ||
                  countFor(g_traceCounts.outData, receiverId, deliveredName) != 1,
                  "Real DCN producer alert did not traverse the (0,0) -> (40,0) -> (75,0) path: relay in="
                  << countFor(g_traceCounts.inData, relayId, deliveredName)
                  << " relay out=" << countFor(g_traceCounts.outData, relayId, deliveredName)
                  << " receiver in=" << countFor(g_traceCounts.inData, receiverId, deliveredName));
  NS_ABORT_MSG_IF(countFor(g_receipts, relayId, deliveredName) != 1 ||
                  countFor(g_receipts, receiverId, deliveredName) != 1 ||
                  countFor(g_receipts, g_source->GetId(), deliveredName) != 0 ||
                  countFor(g_traceCounts.inData, g_source->GetId(), deliveredName) != 1 ||
                  countFor(g_traceCounts.outData, g_source->GetId(), deliveredName) != 1,
                  "First DCN alert did not produce exactly one relay and receiver application receipt");
  NS_ABORT_MSG_IF(countFor(g_receipts, outOfScopeId, deliveredName) != 0 ||
                  countFor(g_traceCounts.outData, outOfScopeId, deliveredName) != 0,
                  "Out-of-scope node received or relayed the DCN alert");

  NS_ABORT_MSG_IF(countFor(g_traceCounts.inData, relayId, cancelledName) != 2 ||
                  countFor(g_receipts, relayId, cancelledName) != 1 ||
                  countFor(g_traceCounts.outData, relayId, cancelledName) != 0 ||
                  countFor(g_traceCounts.inData, receiverId, cancelledName) != 0 ||
                  countFor(g_receipts, receiverId, cancelledName) != 0,
                  "Duplicate DCN copy did not cancel pending relay after one local app receipt");
  NS_ABORT_MSG_IF(countFor(g_traceCounts.inData, relayId, staleName) != 1 ||
                  countFor(g_receipts, relayId, staleName) != 0 ||
                  countFor(g_traceCounts.outData, relayId, staleName) != 0,
                  "DCN accepted an alert with a stale creation timestamp");
}

void
ConnectTraces(const NodeContainer& nodes)
{
  for (auto it = nodes.Begin(); it != nodes.End(); ++it) {
    Ptr<Node> node = *it;
    auto l3 = ndn::L3Protocol::getL3Protocol(node);
    NS_ABORT_MSG_IF(!l3->TraceConnectWithoutContext(
                      "OutInterests", MakeBoundCallback(&TraceOutInterest, node->GetId())) ||
                    !l3->TraceConnectWithoutContext(
                      "InInterests", MakeBoundCallback(&TraceInInterest, node->GetId())) ||
                    !l3->TraceConnectWithoutContext(
                      "OutData", MakeBoundCallback(&TraceOutData, node->GetId())) ||
                    !l3->TraceConnectWithoutContext(
                      "InData", MakeBoundCallback(&TraceInData, node->GetId())),
                    "Could not connect NDN packet traces for comparison fixture");
  }
}

void
InstallConsumers(const NodeContainer& nodes)
{
  ndn::AppHelper consumer("ns3::ndn::ComparisonAlertConsumer");
  consumer.SetAttribute("StartTime", TimeValue(MilliSeconds(100)));
  consumer.SetAttribute("StopTime", TimeValue(Seconds(20)));
  consumer.SetAttribute("Prefix", StringValue("/alert/emergency/veh"));
  consumer.SetAttribute("LifeTime", TimeValue(Seconds(15)));
  for (auto it = nodes.Begin(); it != nodes.End(); ++it) {
    consumer.Install(*it);
  }
}

void
InstallProducer(bool pushMode)
{
  ndn::AppHelper producer("ns3::ndn::RandomAlertProducer");
  producer.SetAttribute("StartTime", TimeValue(Seconds(1)));
  producer.SetAttribute("StopTime", TimeValue(pushMode ? Seconds(1.1) : Seconds(4.5)));
  producer.SetAttribute("Prefix", StringValue(
    "/alert/emergency/veh/" + std::to_string(g_source->GetId())));
  producer.SetAttribute("Interval", TimeValue(pushMode ? Seconds(10) : Seconds(2)));
  producer.SetAttribute("PayloadSize", UintegerValue(64));
  producer.SetAttribute("Threshold", DoubleValue(1.0));

  auto apps = producer.Install(g_source);
  auto app = DynamicCast<ndn::RandomAlertProducer>(apps.Get(0));
  NS_ABORT_MSG_IF(app == nullptr, "Could not install the real emergency producer");
  app->SetZoR(g_scope);
  app->ConfigureBenchmark(100 + g_source->GetId());
  NS_ABORT_MSG_IF(!app->TraceConnectWithoutContext("AlertSent", MakeCallback(&RecordProduced)),
                  "Could not connect to the real producer's AlertSent trace");
}

void
InstallWireless(const NodeContainer& nodes)
{
  YansWifiChannelHelper channel;
  channel.AddPropagationLoss("ns3::RangePropagationLossModel",
                              "MaxRange", DoubleValue(50.0));
  // A 50 km/s constant propagation speed gives 1 ms at the 50 m radio edge.
  channel.SetPropagationDelay("ns3::ConstantSpeedPropagationDelayModel",
                              "Speed", DoubleValue(50000.0));

  YansWifiPhyHelper phy;
  phy.SetChannel(channel.Create());
  WifiHelper wifi;
  wifi.SetStandard(WIFI_STANDARD_80211p);
  wifi.SetRemoteStationManager("ns3::ConstantRateWifiManager",
                               "DataMode", StringValue("OfdmRate6Mbps"),
                               "ControlMode", StringValue("OfdmRate6Mbps"));
  WifiMacHelper mac;
  mac.SetType("ns3::AdhocWifiMac");
  wifi.Install(phy, mac, nodes);
}

void
AddMobility(Ptr<Node> node, const Vector& position)
{
  auto mobility = CreateObject<ConstantPositionMobilityModel>();
  mobility->SetPosition(position);
  node->AggregateObject(mobility);
}

bool
IsContextFace(Ptr<Node> node, const std::string& faceName)
{
  auto context = node->GetObject<caf::Context>();
  const auto faceId = context->GetFaceIdFor(faceName);
  return faceId != 0 && context->GetContextFor(faceId) == faceName;
}

void
RunFixture(bool pushMode)
{
  g_isPush = pushMode;
  caf::SetForwardingMode(pushMode ? caf::FORWARDING_PUSH_VNDN : caf::FORWARDING_DCN_ROUNDABOUT);
  g_scope = std::make_shared<caf::PolygonZoR>(std::vector<caf::Point>{
    {-5, -5}, {80, -5}, {80, 5}, {-5, 5}
  });

  NodeContainer vehicles;
  vehicles.Create(4);
  g_source = vehicles.Get(0);
  g_relay = vehicles.Get(1);
  g_receiver = vehicles.Get(2);
  g_outOfScope = vehicles.Get(3);
  AddMobility(g_source, Vector(0, 0, 0));
  AddMobility(g_relay, Vector(40, 0, 0));
  AddMobility(g_receiver, Vector(75, 0, 0));
  AddMobility(g_outOfScope, Vector(0, 40, 0));
  caf::setupContext(vehicles, [](Ptr<caf::Context> context) {
    context->SetNodeType(caf::NODE_TYPE_VEHICLE);
    context->SetNodeStatus(caf::NODE_STATUS_ACTIVE);
    context->GetAlertStore()->SetMaxSize(4);
  });

  NodeContainer allNodes = vehicles;
  NodeContainer rsus;
  if (pushMode) {
    rsus.Create(1);
    g_rsu = rsus.Get(0);
    AddMobility(g_rsu, Vector(0, 5, 0));
    caf::setupContext(rsus, [](Ptr<caf::Context> context) {
      context->SetNodeType(caf::NODE_TYPE_RSU);
      context->SetNodeStatus(caf::NODE_STATUS_ACTIVE);
      context->GetAlertStore()->SetMaxSize(4);
    });
    allNodes.Add(rsus);
  }

  InstallWireless(allNodes);
  caf::StackHelper stack;
  stack.setEnableHello(false);
  stack.setStartTime(Seconds(0));
  stack.Install(allNodes, true, 16);

  const auto primaryFace = pushMode ? caf::Context::V2X_FACE : caf::Context::V2V_FACE;
  NS_ABORT_MSG_IF(!IsContextFace(g_source, primaryFace) ||
                  !IsContextFace(g_relay, primaryFace) ||
                  !IsContextFace(g_receiver, primaryFace) ||
                  !IsContextFace(g_outOfScope, primaryFace),
                  "Comparison nodes are missing the expected shared wireless face");
  if (pushMode) {
    NS_ABORT_MSG_IF(!IsContextFace(g_rsu, caf::Context::V2X_FACE),
                    "Passive Push RSU is missing its shared V2X face");
  }
  auto sourceContext = g_source->GetObject<caf::Context>();
  const auto sourceFaceId = sourceContext->GetFaceIdFor(primaryFace);
  g_sourceWirelessFace = ndn::L3Protocol::getL3Protocol(g_source)->getFaceById(sourceFaceId);
  NS_ABORT_MSG_IF(g_sourceWirelessFace == nullptr, "Source wireless face lookup failed");

  ConnectTraces(allNodes);
  NodeContainer consumers;
  consumers.Add(g_relay);
  consumers.Add(g_receiver);
  consumers.Add(g_outOfScope);
  InstallConsumers(consumers);
  InstallProducer(pushMode);

  if (pushMode) {
    Simulator::Schedule(Seconds(2), &ProbeDataAlone);
    Simulator::Schedule(Seconds(3), &ProbeMismatchedData);
    Simulator::Schedule(Seconds(4), &ProbeExpiredBeacon);
    Simulator::Schedule(Seconds(6), &VerifyPush);
  }
  else {
    Simulator::Schedule(Seconds(12), std::function<void()>([] {
      const auto staleName = MakeAlertName(g_source->GetId(), 999, 0);
      g_probeNames.push_back(staleName);
      SendData(staleName);
    }));
    Simulator::Schedule(Seconds(13), &VerifyDcn);
  }

  Simulator::Stop(Seconds(pushMode ? 7 : 14));
  Simulator::Run();
  Simulator::Destroy();
}

} // namespace
} // namespace ns3

namespace ns3 {
namespace ndn {

void
ComparisonAlertConsumer::doReceive(std::shared_ptr<const ::ndn::Data> data)
{
  ++g_receipts[GetNode()->GetId()][data->getName().toUri()];
}

} // namespace ndn
} // namespace ns3

int
main(int argc, char* argv[])
{
  std::string mode;
  ns3::CommandLine cmd;
  cmd.AddValue("mode", "Comparison path to test: push-vndn or dcn-roundabout", mode);
  cmd.Parse(argc, argv);
  NS_ABORT_MSG_IF(mode != "push-vndn" && mode != "dcn-roundabout",
                  "Specify --mode=push-vndn or --mode=dcn-roundabout");
  ns3::RunFixture(mode == "push-vndn");
  return 0;
}
