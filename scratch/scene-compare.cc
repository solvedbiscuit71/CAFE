#include "ns3/core-module.h"
#include "ns3/network-module.h"
#include "ns3/node-container.h"
#include "ns3/mobility-module.h"
#include "ns3/ndnSIM-module.h"
#include "ns3/nstime.h"
#include "ns3/object.h"
#include "ns3/point-to-point-helper.h"

#include "ns3/random-variable-stream.h"
#include "ns3/simulator.h"
#include "scratch-utils.h"

#include "helper/caf-stack-helper.hpp"

#include "model/caf-context.hpp"
#include "model/caf-zor.hpp"

#include "apps/random-alert-producer.hpp"
#include "alert-trace.h"
#include "alert-trace-compare.h"
#include "model/ndn-l3-protocol.hpp"

#include <boost/date_time/dst_rules.hpp>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <numeric>
#include <vector>
#include <string>
#include <sstream>
#include <iomanip>
#include <fstream>

namespace ns3 {

// ------------------------------------------------------------
// Middle placement spacing function
// ------------------------------------------------------------
double
h (double r, double w)
{
  return std::sqrt (4.0 * r * r - w * w);
}

static uint32_t gBatchProgressCurrent = 0;
static uint32_t gBatchProgressTotal = 0;

void ShowProgress(double start, double stop) {
  double now = Simulator::Now().GetSeconds();
  double progress = (now - start) / (stop - start);

  // Ensure progress doesn't exceed 100% due to precision
  if (progress > 1.0) progress = 1.0;

  int barWidth = 50;
  std::cout << "\r";
  if (gBatchProgressTotal > 0) {
    std::cout << "(" << gBatchProgressCurrent << "/" << gBatchProgressTotal << ") ";
  }
  std::cout << "[";
  int pos = barWidth * progress;
  for (int i = 0; i < barWidth; ++i) {
    if (i < pos) std::cout << "=";
    else if (i == pos) std::cout << ">";
    else std::cout << " ";
  }

  // Schedule the next update if the simulation isn't finished
  if (progress < 1.0) {
    std::cout << "] " << std::fixed << std::setprecision(1) << (progress * 100.0) << " %" << std::flush;

    // Update every 100ms of simulation time
    Simulator::Schedule(MilliSeconds(100), &ShowProgress, start, stop);
  }
}

void
InstallApplication(Ptr<Node> node, std::shared_ptr<caf::ZoR> zor, Time startTime, Time stopTime,
                   double threshold, bool benchmark)
{
  // static variables are initialized only once
  static ndn::AppHelper producerHelper("ns3::ndn::RandomAlertProducer");
  producerHelper.SetAttribute("StartTime", TimeValue(startTime));
  producerHelper.SetAttribute("StopTime", TimeValue(stopTime));
  producerHelper.SetAttribute("Prefix", StringValue("/alert/emergency/veh/" + std::to_string(node->GetId())));
  producerHelper.SetAttribute("Interval", StringValue("0s")); // only once
  producerHelper.SetAttribute("PayloadSize", UintegerValue(64));
  producerHelper.SetAttribute("Threshold", DoubleValue(threshold));

  auto app = DynamicCast<ndn::RandomAlertProducer>(producerHelper.Install(node).Get(0));
  app->SetZoR(zor);
  if (benchmark) {
    app->ConfigureBenchmark(100 + node->GetId());
  }
}

int
main (int argc, char *argv[])
{
  const double txRadius = 50.0;
  const double roadWidth = 21.0;
  const double maxRange = 400.0; // extend 400m in all directions

  // ------------------------------------------------------------
  // Command-line parameter
  // ------------------------------------------------------------
  double startTime = 60.0;
  double stopTime = 120.0;
  double availability = 1.0;
  bool enableHello = false;
  double threshold = 0.5;
  uint32_t batchProgressCurrent = 0;
  uint32_t batchProgressTotal = 0;
  std::string forwarding = "geocast";
  std::string alertTraceFile;
  std::string mobilityTraceFile = "trace/scene.tcl";
  bool benchmark = false;

  CommandLine cmd;
  cmd.AddValue("startTime", "Start time (default: 60s)", startTime);
  cmd.AddValue("stopTime", "Stop time (default: 90s)", stopTime);
  cmd.AddValue("availability", "Fraction of RSUs to keep active [0,1] (default: 1)", availability);
  cmd.AddValue("enableHello", "Whether to enable hello messages or not (default: false)", enableHello);
  cmd.AddValue("threshold", "Probability threshold for alert producer (default: 0.5)", threshold);
  cmd.AddValue("batchProgressCurrent", "Current batch simulation number", batchProgressCurrent);
  cmd.AddValue("batchProgressTotal", "Total batch simulation count", batchProgressTotal);
  cmd.AddValue("alertTrace", "CSV alert trace output path (empty disables tracing)", alertTraceFile);
  cmd.AddValue("forwarding", "Alert forwarding mode (geocast|broadcast|push-vndn|dcn-roundabout)", forwarding);
  cmd.AddValue("benchmark", "Enable paired comparison workload and tracing", benchmark);
  cmd.AddValue("mobilityTrace", "ns-2 mobility trace path", mobilityTraceFile);
  cmd.Parse (argc, argv);
  gBatchProgressCurrent = batchProgressCurrent;
  gBatchProgressTotal = batchProgressTotal;

  if (!(availability >= 0.0 && availability <= 1.0)) {
    std::cerr << "Invalid availability: " << availability << " (expected [0,1])" << std::endl;
    return 1;
  }

  if (forwarding == "geocast") {
    caf::SetForwardingMode(caf::FORWARDING_GEOBROADCAST);
  } else if (forwarding == "broadcast") {
    caf::SetForwardingMode(caf::FORWARDING_BROADCAST);
  } else if (forwarding == "push-vndn") {
    caf::SetForwardingMode(caf::FORWARDING_PUSH_VNDN);
  } else if (forwarding == "dcn-roundabout") {
    caf::SetForwardingMode(caf::FORWARDING_DCN_ROUNDABOUT);
  } else {
    std::cerr << "Unknown forwarding mode: " << forwarding
              << " (expected geocast|broadcast|push-vndn|dcn-roundabout)" << std::endl;
    return 1;
  }

  const bool isComparator = forwarding == "push-vndn" || forwarding == "dcn-roundabout";
  if (isComparator && !benchmark) {
    std::cerr << "push-vndn and dcn-roundabout require --benchmark" << std::endl;
    return 1;
  }
  if (isComparator && enableHello) {
    std::cerr << "Hello is not supported by comparison forwarding modes" << std::endl;
    return 1;
  }
  if (forwarding == "dcn-roundabout" && availability != 0.0) {
    std::cerr << "dcn-roundabout requires --availability=0" << std::endl;
    return 1;
  }
  if (benchmark && alertTraceFile.empty()) {
    std::cerr << "--benchmark requires --alertTrace" << std::endl;
    return 1;
  }

  std::cout << "CLI arguments:" << '\n' 
            << "| startTime="<<startTime << '\n'
            << "| stopTime="<<stopTime << '\n'
            << "| availability="<<availability << '\n'
            << "| enableHello="<<enableHello << '\n'
            << "| threshold="<<threshold << '\n'
            << "| forwarding="<<forwarding << std::endl;

  // ------------------------------------------------------------
  // Input trace
  // ------------------------------------------------------------
  const std::string& traceFile = mobilityTraceFile;
  if (benchmark) {
    std::ifstream mobilityInput(traceFile);
    if (!mobilityInput || mobilityInput.peek() == std::ifstream::traits_type::eof()) {
      std::cerr << "Benchmark mobility trace is missing, unreadable, or empty: " << traceFile << std::endl;
      return 1;
    }
  }

  // ------------------------------------------------------------
  // Generate RSU positions
  // ------------------------------------------------------------
  std::vector<Vector> rsuPositions;

  // Centre node
  rsuPositions.emplace_back (Vector (0.0, 0.0, 0.0));

  double dx = h (txRadius, roadWidth);
  int maxLayer = static_cast<int> (maxRange / dx);

  // +X direction
  for (int i = 1; i <= maxLayer; ++i) {
    rsuPositions.emplace_back (Vector (i * dx, 0.0, 0.0));
  }

  // -X direction
  for (int i = 1; i <= maxLayer; ++i) {
    rsuPositions.emplace_back (Vector (-i * dx, 0.0, 0.0));
  }

  // +Y direction
  for (int i = 1; i <= maxLayer; ++i) {
    rsuPositions.emplace_back (Vector (0.0, i * dx, 0.0));
  }

  // -Y direction
  for (int i = 1; i <= maxLayer; ++i) {
    rsuPositions.emplace_back (Vector (0.0, -i * dx, 0.0));
  }

  uint32_t numRsu = rsuPositions.size ();
  NodeContainer rsuNodes = createNodeAt (numRsu, rsuPositions);

  for (uint32_t i = 0; i < rsuPositions.size (); ++i) {
    std::cout << "Deploy rsu("<<i<<") at {"<<rsuPositions[i].x<<","<<rsuPositions[i].y<<"}" << std::endl;
  }

  // ------------------------------------------------------------
  // Mobility (vehicles)
  // ------------------------------------------------------------
  uint32_t numVehicles;
  double duration;
  NodeLifetime vehicleLifetime;

  ParseMobilityTrace (traceFile, numVehicles, vehicleLifetime, duration);
  if (benchmark) {
    if (vehicleLifetime.empty() || vehicleLifetime.size() != numVehicles) {
      std::cerr << "Benchmark mobility trace contains no usable vehicle lifetimes" << std::endl;
      return 1;
    }
    for (uint32_t id = 0; id < numVehicles; ++id) {
      if (vehicleLifetime.find(id) == vehicleLifetime.end()) {
        std::cerr << "Benchmark mobility trace IDs must be contiguous from zero" << std::endl;
        return 1;
      }
    }
  }

  NodeContainer vehicleNodes = createNodeWith (numVehicles, traceFile);
  if (benchmark && NodeList::GetNNodes() >= 100000) {
    std::cerr << "Benchmark requires fewer than 100000 ns-3 nodes" << std::endl;
    return 1;
  }
  
  // ------------------------------------------------------------
  // Set Context object
  // ------------------------------------------------------------
 
  caf::setupContext(rsuNodes, [](Ptr<caf::Context> ctx) {
    ctx->SetNodeType(caf::NODE_TYPE_RSU);
    ctx->SetNodeStatus(caf::NODE_STATUS_ACTIVE);
  });

  caf::setupContext(vehicleNodes, [](Ptr<caf::Context> ctx) {
    ctx->SetNodeType(caf::NODE_TYPE_VEHICLE);
    ctx->SetNodeStatus(caf::NODE_STATUS_ACTIVE);
  });

  std::vector<bool> rsuActive(numRsu, true);
  uint32_t numDisabled = static_cast<uint32_t>(
      std::floor((1.0 - availability) * static_cast<double>(numRsu)));
  if (numDisabled > numRsu) numDisabled = numRsu;

  std::vector<uint32_t> order(numRsu);
  std::iota(order.begin(), order.end(), 0);
  auto rsuRand = CreateObject<UniformRandomVariable>();
  if (benchmark) {
    rsuRand->SetStream(1);
  }
  for (uint32_t i = numRsu; i > 1; --i) {
    uint32_t j = rsuRand->GetInteger(0, i - 1);
    std::swap(order[i - 1], order[j]);
  }
  for (uint32_t i = 0; i < numDisabled; ++i) {
    uint32_t id = order[i];
    rsuActive[id] = false;
    rsuNodes.Get(id)->GetObject<caf::Context>()
        ->SetNodeStatus(caf::NODE_STATUS_INACTIVE);
    std::cout << "Disable rsu(" << id << ") at {"
              << rsuPositions[id].x << "," << rsuPositions[id].y << "}"
              << std::endl;
  }

  // ------------------------------------------------------------
  // Install NetDevice
  // ------------------------------------------------------------
  SetDefaultP2PConfig();
  PointToPointHelper p2p;
  
  for (int i=0; i<4; i++) {
    int k=1 + i * maxLayer;
    
    if (rsuActive[0] && rsuActive[k]) {
      p2p.Install(rsuNodes.Get(0), rsuNodes.Get(k));
    }
    for (int j=0; j<maxLayer-1; j++) {
      if (rsuActive[k + j] && rsuActive[k + j + 1]) {
        p2p.Install(rsuNodes.Get(k+j), rsuNodes.Get(k+j+1));
      }
    }
  }

  NodeContainer adhocNodes;
  adhocNodes.Add(rsuNodes);
  adhocNodes.Add(vehicleNodes);
  SetupWifiNetDevice(adhocNodes, benchmark);

  // ------------------------------------------------------------
  // Install CAFE stack
  // ------------------------------------------------------------
  caf::StackHelper stackHelper;
  stackHelper.setEnableHello(enableHello);
  stackHelper.setStartTime(Seconds(startTime));
  stackHelper.Install(rsuNodes);
  stackHelper.Install(vehicleNodes, true);

  // ------------------------------------------------------------
  // Install Application
  // ------------------------------------------------------------
  ndn::AppHelper consumerHelper("ns3::ndn::AlertConsumer");
  consumerHelper.SetAttribute("StartTime", TimeValue(Seconds(startTime)));
  consumerHelper.SetAttribute("Prefix", StringValue("/alert/emergency/veh"));
  consumerHelper.SetAttribute("LifeTime", StringValue("120s"));
  consumerHelper.Install(vehicleNodes);

  auto zor = std::make_shared<caf::CompositeZoR>();
  zor->append(std::make_unique<caf::CircleZoR>(caf::Point{0, 0}, 50.0));
  zor->append(std::make_unique<caf::PolygonZoR>(std::vector<caf::Point>{
    {10, 200},
    {10, -200},
    {-10, -200},
    {-10, 200},
  }));
  zor->append(std::make_unique<caf::PolygonZoR>(std::vector<caf::Point>{
    {200, 10},
    {200, -10},
    {-200, -10},
    {-200, 10},
  }));
  
  auto rand = CreateObject<UniformRandomVariable>();
  if (benchmark) {
    rand->SetStream(2);
  }

  for (const auto& it: vehicleLifetime) {
    auto nodeId = it.first;
    auto inTime = it.second.first + 30 + rand->GetValue(); // +30seconds buffer time
    auto outTime = it.second.second;

    // skip node before saturation and after simulation
    if (inTime <= startTime || inTime >= stopTime) continue;
    if (benchmark && (inTime >= stopTime - 0.1 || inTime >= outTime)) continue;

    Ptr<Node> node = vehicleNodes.Get(nodeId);
    if (node == nullptr)
      continue;
    
    Ptr<caf::Context> ctx = node->GetObject<caf::Context>();
    if (!ctx || ctx->GetNodeType() != caf::NODE_TYPE_VEHICLE)
      continue;

    InstallApplication(node, zor, Seconds(inTime), Seconds(outTime), threshold, benchmark);
    std::cout << "Install application on vehicle("<< node->GetId() <<") at="<<inTime<<"s" << std::endl;
  }

  std::unique_ptr<ndn::AlertTrace> alertTrace;
  std::unique_ptr<ndn::AlertTraceCompare> compareTrace;
  if (!alertTraceFile.empty()) {
    if (benchmark) {
      compareTrace = std::make_unique<ndn::AlertTraceCompare>(
          alertTraceFile, vehicleNodes, vehicleLifetime, rsuNodes, rsuActive, zor);
      if (!compareTrace->IsOpen()) {
        std::cerr << "Cannot open alert trace file: " << alertTraceFile << std::endl;
        return 1;
      }
    } else {
      alertTrace = std::make_unique<ndn::AlertTrace>(alertTraceFile);
      if (!alertTrace->IsOpen()) {
        std::cerr << "Cannot open alert trace file: " << alertTraceFile << std::endl;
        return 1;
      }
    }

    if (isComparator) {
      for (uint32_t i = 0; i < NodeList::GetNNodes(); ++i) {
        Ptr<Node> node = NodeList::GetNode(i);
        Ptr<caf::Context> ctx = node->GetObject<caf::Context>();
        if (ctx && ctx->GetNodeStatus() == caf::NODE_STATUS_ACTIVE) {
          ctx->GetAlertStore()->SetMaxSize(numVehicles);
        }
      }
    }

    for (uint32_t i = 0; i < NodeList::GetNNodes(); ++i) {
      Ptr<Node> node = NodeList::GetNode(i);

      if (alertTrace) {
        if (Ptr<caf::Context> ctx = node->GetObject<caf::Context>()) {
          ctx->TraceConnectWithoutContext(
              "AlertIncoming", MakeCallback(&ndn::AlertTrace::OnIncoming, alertTrace.get()));
          ctx->TraceConnectWithoutContext(
              "AlertDuplicate", MakeCallback(&ndn::AlertTrace::OnDuplicate, alertTrace.get()));
        }
      }
      else if (compareTrace) {
        if (Ptr<caf::Context> ctx = node->GetObject<caf::Context>()) {
          ctx->TraceConnectWithoutContext(
              "AlertIncoming", MakeCallback(&ndn::AlertTraceCompare::OnIncoming, compareTrace.get()));
          ctx->TraceConnectWithoutContext(
              "AlertDuplicate", MakeCallback(&ndn::AlertTraceCompare::OnDuplicate, compareTrace.get()));
        }
      }

      for (uint32_t j = 0; j < node->GetNApplications(); ++j) {
        Ptr<Application> app = node->GetApplication(j);
        if (alertTrace) {
          app->TraceConnectWithoutContext(
              "AlertSent", MakeCallback(&ndn::AlertTrace::OnSend, alertTrace.get()));
          app->TraceConnectWithoutContext(
              "ReceivedDatas", MakeCallback(&ndn::AlertTrace::OnReceive, alertTrace.get()));
        } else if (compareTrace) {
          app->TraceConnectWithoutContext(
              "AlertSent", MakeCallback(&ndn::AlertTraceCompare::OnSend, compareTrace.get()));
          app->TraceConnectWithoutContext(
              "ReceivedDatas", MakeCallback(&ndn::AlertTraceCompare::OnReceive, compareTrace.get()));
        }
      }

      if (compareTrace) {
        Ptr<ndn::L3Protocol> l3 = node->GetObject<ndn::L3Protocol>();
        if (l3) {
          l3->TraceConnectWithoutContext(
              "InData", MakeBoundCallback(&ndn::AlertTraceCompare::OnIncomingData,
                                           compareTrace.get(), node->GetId()));
          l3->TraceConnectWithoutContext(
              "OutData", MakeBoundCallback(&ndn::AlertTraceCompare::OnOutgoingData,
                                           compareTrace.get(), node->GetId()));
          l3->TraceConnectWithoutContext(
              "OutInterests", MakeBoundCallback(&ndn::AlertTraceCompare::OnOutgoingInterest,
                                                 compareTrace.get(), node->GetId()));
        }
      }
    }
  }

  // ------------------------------------------------------------
  Simulator::Stop (Seconds (stopTime));
  std::cout << "Simulator duration set to " << stopTime << " seconds" << std::endl;
  Simulator::Schedule(Seconds(startTime), &ShowProgress, startTime, stopTime);
  Simulator::Run ();
  Simulator::Destroy ();
  
  std::cout << '\n'
            << "Simulation completed" << std::endl;

  return 0;
}

} // namespace ns3

int
main (int argc, char *argv[])
{
  return ns3::main (argc, argv);
}
