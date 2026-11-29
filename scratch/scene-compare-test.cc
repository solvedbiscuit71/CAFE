#include "apps/alert-consumer.hpp"
#include "apps/random-alert-producer.hpp"
#include "helper/ndn-app-helper.hpp"
#include "helper/caf-stack-helper.hpp"
#include "ndn-cxx/lp/sender-position-tag.hpp"
#include "ndn-cxx/lp/tags.hpp"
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
  const auto position = g_source->GetObject<MobilityModel>()->GetPosition();
  data->setTag(std::make_shared<ndn::lp::SenderPositionTag>(
    std::make_tuple(position.x, position.y, position.z)));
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
  beacon.setInterestLifetime(::ndn::time::milliseconds(caf::pushBeaconLifetimeMs));
  beacon.setHopLimit(caf::pushBeaconHopLimit);
  beacon.setTag(std::make_shared<ndn::lp::SenderTypeTag>(caf::NODE_TYPE_VEHICLE));
  const auto position = g_source->GetObject<MobilityModel>()->GetPosition();
  beacon.setTag(std::make_shared<ndn::lp::SenderPositionTag>(
    std::make_tuple(position.x, position.y, position.z)));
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
  Simulator::Schedule(MilliSeconds(caf::pushDataLeadTimeMs), &SendData, dataName);
}

void
ProbeExpiredBeacon()
{
  const auto dataName = MakeAlertName(g_source->GetId(), 103, Simulator::Now().GetNanoSeconds());
  g_probeNames.push_back(dataName);
  SendBeacon(dataName);
  Simulator::Schedule(MilliSeconds(caf::pushBeaconLifetimeMs + 25), &SendData, dataName);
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
  NS_ABORT_MSG_IF(!name[prefix.size()].isNumber() ||
                  !name[prefix.size() + 1].isSequenceNumber() ||
                  !name[prefix.size() + 2].isVersion() ||
                  !name[prefix.size() + 3].isZoR(),
                  "Benchmark alert name has untyped number/sequence/version/ZoR components: " << name);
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
  ::ndn::Name beaconName = caf::PushBeaconPrefix();
  beaconName.append(name);

  NS_ABORT_MSG_IF(countFor(g_traceCounts.outBeacons, sourceId, beaconName) != 1 ||
                  countFor(g_traceCounts.outBeacons, relayId, beaconName) != 1 ||
                  countFor(g_traceCounts.outBeacons, receiverId, beaconName) != 1 ||
                  countFor(g_traceCounts.outBeacons, outOfScopeId, beaconName) != 0 ||
                  countFor(g_traceCounts.outBeacons, rsuId, beaconName) != 0,
                  "Push beacon origination counts source="
                  << countFor(g_traceCounts.outBeacons, sourceId, beaconName)
                  << " relay=" << countFor(g_traceCounts.outBeacons, relayId, beaconName)
                  << " receiver=" << countFor(g_traceCounts.outBeacons, receiverId, beaconName)
                  << " outOfScope=" << countFor(g_traceCounts.outBeacons, outOfScopeId, beaconName)
                  << " rsu=" << countFor(g_traceCounts.outBeacons, rsuId, beaconName));
  for (uint32_t nodeId : {relayId, receiverId, outOfScopeId, rsuId}) {
    NS_ABORT_MSG_IF(countFor(g_traceCounts.inBeacons, nodeId, beaconName) < 1,
                    "Push beacon did not reach every in-range fixture node");
  }
  NS_ABORT_MSG_IF(countFor(g_traceCounts.outData, sourceId, name) != 1 ||
                  countFor(g_traceCounts.outData, relayId, name) != 1 ||
                  countFor(g_traceCounts.outData, receiverId, name) != 1 ||
                  countFor(g_traceCounts.outData, outOfScopeId, name) != 0 ||
                  countFor(g_traceCounts.outData, rsuId, name) != 0,
                  "Push Data origination counts source=" << countFor(g_traceCounts.outData, sourceId, name)
                  << " relay=" << countFor(g_traceCounts.outData, relayId, name)
                  << " receiver=" << countFor(g_traceCounts.outData, receiverId, name)
                  << " outOfScope=" << countFor(g_traceCounts.outData, outOfScopeId, name)
                  << " rsu=" << countFor(g_traceCounts.outData, rsuId, name)
                  << " inRelay=" << countFor(g_traceCounts.inData, relayId, name)
                  << " inReceiver=" << countFor(g_traceCounts.inData, receiverId, name)
                  << " receiptRelay=" << countFor(g_receipts, relayId, name)
                  << " receiptReceiver=" << countFor(g_receipts, receiverId, name));
  for (uint32_t nodeId : {relayId, receiverId, outOfScopeId, rsuId}) {
    NS_ABORT_MSG_IF(countFor(g_traceCounts.inData, nodeId, name) < 1,
                    "Push Data did not reach every in-range fixture node");
  }
  NS_ABORT_MSG_IF(countFor(g_receipts, relayId, name) != 1 ||
                  countFor(g_receipts, receiverId, name) != 1 ||
                  countFor(g_receipts, outOfScopeId, name) != 0 ||
                  countFor(g_receipts, sourceId, name) != 0,
                  "Push application receipts do not match the in-ZoR target set");
  NS_ABORT_MSG_IF(!HasCachedData(g_rsu, name),
                  "Passive Push RSU did not cache accepted Data");

  NS_ABORT_MSG_IF(g_probeNames.size() != 3,
                  "Push negative-probe fixture did not run all probes");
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
  for (const auto& probeName : g_probeNames) {
    NS_ABORT_MSG_IF(countFor(g_traceCounts.inData, relayId, probeName) != 1,
                    "Push negative probe did not reach the relay for rejection: " << probeName
                    << " count=" << countFor(g_traceCounts.inData, relayId, probeName));
  }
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
InstallProducer()
{
  ndn::AppHelper producer("ns3::ndn::RandomAlertProducer");
  producer.SetAttribute("StartTime", TimeValue(Seconds(1)));
  producer.SetAttribute("StopTime", TimeValue(Seconds(1.1)));
  producer.SetAttribute("Prefix", StringValue(
    "/alert/emergency/veh/" + std::to_string(g_source->GetId())));
  producer.SetAttribute("Interval", TimeValue(Seconds(10)));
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
RunPushFixture()
{
  caf::SetForwardingMode(caf::FORWARDING_PUSH_VNDN);
  g_scope = std::make_shared<caf::PolygonZoR>(std::vector<caf::Point>{
    {-5, -5}, {80, -5}, {80, 5}, {-5, 5}
  });

  NodeContainer vehicles;
  vehicles.Create(4);
  g_source = vehicles.Get(0);
  g_relay = vehicles.Get(1);
  g_receiver = vehicles.Get(2);
  g_outOfScope = vehicles.Get(3);
  AddMobility(g_source, Vector(-40, 0, 0));
  AddMobility(g_relay, Vector(0, 0, 0));
  AddMobility(g_receiver, Vector(40, 0, 0));
  AddMobility(g_outOfScope, Vector(0, 40, 0));
  caf::setupContext(vehicles, [](Ptr<caf::Context> context) {
    context->SetNodeType(caf::NODE_TYPE_VEHICLE);
    context->SetNodeStatus(caf::NODE_STATUS_ACTIVE);
    context->GetAlertStore()->SetMaxSize(16);
    context->GetBeaconStore()->SetMaxSize(16);
  });

  NodeContainer rsus;
  rsus.Create(1);
  g_rsu = rsus.Get(0);
  AddMobility(g_rsu, Vector(0, 5, 0));
  caf::setupContext(rsus, [](Ptr<caf::Context> context) {
    context->SetNodeType(caf::NODE_TYPE_RSU);
    context->SetNodeStatus(caf::NODE_STATUS_ACTIVE);
    context->GetAlertStore()->SetMaxSize(16);
    context->GetBeaconStore()->SetMaxSize(16);
  });
  NodeContainer allNodes = vehicles;
  allNodes.Add(rsus);

  InstallWireless(allNodes);
  caf::StackHelper stack;
  stack.setEnableHello(false);
  stack.setStartTime(Seconds(0));
  stack.Install(allNodes, true, 16);

  const auto primaryFace = caf::Context::V2X_FACE;
  NS_ABORT_MSG_IF(!IsContextFace(g_source, primaryFace) ||
                  !IsContextFace(g_relay, primaryFace) ||
                  !IsContextFace(g_receiver, primaryFace) ||
                  !IsContextFace(g_outOfScope, primaryFace) ||
                  !IsContextFace(g_rsu, primaryFace),
                  "Comparison nodes are missing the expected shared V2X face");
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
  InstallProducer();

  Simulator::Schedule(Seconds(2), &ProbeDataAlone);
  Simulator::Schedule(Seconds(3), &ProbeMismatchedData);
  Simulator::Schedule(Seconds(4), &ProbeExpiredBeacon);
  Simulator::Schedule(Seconds(6), &VerifyPush);

  Simulator::Stop(Seconds(7));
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
main()
{
  ns3::RunPushFixture();
  return 0;
}
