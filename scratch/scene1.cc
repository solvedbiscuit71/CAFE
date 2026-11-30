#include "ns3/core-module.h"
#include "ns3/network-module.h"
#include "ns3/node-container.h"
#include "ns3/mobility-module.h"
#include "ns3/point-to-point-helper.h"
#include "ns3/ndnSIM-module.h"
#include "ns3/netanim-module.h"

#include "scratch-utils.h"
#include "scene1-trace.h"
#include "helper/caf-stack-helper.hpp"
#include "apps/random-alert-producer.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>
#include <string>

#include <sstream>
#include <iomanip>

namespace ns3 {

  // ----------------------------------------------------------------
  // Distance Calculation Formula
  // ----------------------------------------------------------------

double f(double r, double w, double delta) {
  return (2.0 * std::sqrt(r * r - w * w)) + delta;
}

double g(double r, double w, double delta) {
  return (std::sqrt(2.0 * r * r - w * w + r * f(r, w, delta))) + delta;
}

double h(double r, double w, double delta) {
  return (std::sqrt(4.0 * r * r - w * w)) + delta;
}

static void
SetNodeStatus(Ptr<Node> node, caf::NodeStatus status)
{
  Ptr<caf::Context> context = node ? node->GetObject<caf::Context>() : nullptr;
  if (context) {
    context->SetNodeStatus(status);
  }
}

int
main (int argc, char *argv[])
{
  const double txRadius   = 50.0;     // transmission radius
  const double roadLength = 1000.0;   // 1 km road
  const double roadWidth  = 21.0;     // six-lane road

  std::string placement = "one-side";
  double delta = 0.0;
  std::string traceFile = "trace/scene1.tcl";
  std::string alertTraceFile;
  double alertProbability = 0.5;
  double stopTime = -1.0;

  // ----------------------------------------------------------------
  // Command-line parameters
  // ----------------------------------------------------------------
  CommandLine cmd;
  cmd.AddValue("placement", "Placement Strategy: one-side | both-side | middle", placement);
  cmd.AddValue("delta", "Deviation from the maximum distance (in meters)", delta);
  cmd.AddValue("traceFile", "SUMO mobility trace file", traceFile);
  cmd.AddValue("alertTrace", "Alert/PHY CSV output path", alertTraceFile);
  cmd.AddValue("alertProbability", "Per-vehicle alert probability", alertProbability);
  cmd.AddValue("stopTime", "Simulation stop time (<= 0 uses trace duration + 1 s)", stopTime);
  cmd.Parse(argc, argv);

  if (!std::isfinite(alertProbability) || alertProbability < 0.0 || alertProbability > 1.0) {
    std::cerr << "alertProbability must be within [0,1]" << std::endl;
    return 1;
  }

  std::ostringstream oss;
  oss << "netanim/scene1-" << placement << "-"
      << std::fixed << std::setprecision(1) << delta
      << ".xml";

  std::string animFile = oss.str();
  // ----------------------------------------------------------------
  // Select spacing function
  // ----------------------------------------------------------------
  double dx, dy;
  double x = 0.0;
  double y = -roadWidth/2;
  double z = 0.0;

  if (placement == "one-side") {
    dx = f(txRadius, roadWidth, delta);
    dy = 0.0;
  }
  else if (placement == "both-side") {
    dx = g(txRadius, roadWidth, delta);
    dy = roadWidth;
  }
  else if (placement == "middle") {
    dx = h(txRadius, roadWidth, delta);
    dy = 0.0;
    y = 0.0;
  }
  else {
    NS_FATAL_ERROR("Invalid placement strategy: " << placement);
  }

  // ----------------------------------------------------------------
  // Generate RSU positions from (0,0,0) to 1 km
  // ----------------------------------------------------------------
  std::vector<Vector> rsuPositions;

  while (x <= roadLength) {
    rsuPositions.emplace_back(Vector(x, y, z));
    x += dx;
    y += dy;
    dy = -dy; // alternate between +/- dy
  }

  uint32_t numRsu = rsuPositions.size();
  NodeContainer rsuNodes = createNodeAt(numRsu, rsuPositions);

  // ----------------------------------------------------------------
  // Mobility, node roles, Wi-Fi, and CAF stack
  // ----------------------------------------------------------------
  uint32_t numVehicles;
  double duration;
  NodeLifetime vehicleLifetime;

  ParseMobilityTrace(traceFile,
                     numVehicles,
                     vehicleLifetime,
                     duration);

  NodeContainer vehicleNodes = createNodeWith(numVehicles, traceFile);

  caf::setupContext(rsuNodes, [](Ptr<caf::Context> ctx) {
    ctx->SetNodeType(caf::NODE_TYPE_RSU);
    ctx->SetNodeStatus(caf::NODE_STATUS_ACTIVE);
  });
  caf::setupContext(vehicleNodes, [](Ptr<caf::Context> ctx) {
    ctx->SetNodeType(caf::NODE_TYPE_VEHICLE);
    ctx->SetNodeStatus(caf::NODE_STATUS_ACTIVE);
  });

  SetDefaultP2PConfig();
  PointToPointHelper p2p;
  for (uint32_t i = 1; i < numRsu; ++i) {
    p2p.Install(rsuNodes.Get(i - 1), rsuNodes.Get(i));
  }

  NodeContainer adhocNodes;
  adhocNodes.Add(rsuNodes);
  adhocNodes.Add(vehicleNodes);
  SetupWifiNetDevice(adhocNodes);

  caf::StackHelper stackHelper;
  stackHelper.setStartTime(Seconds(0.0));
  stackHelper.setEnableHello(true);
  stackHelper.Install(rsuNodes);
  stackHelper.setEnableHello(false);
  stackHelper.Install(vehicleNodes, true);

  const double simStop = stopTime > 0.0 ? stopTime : duration + 1.0;
  auto zor = std::make_shared<caf::PolygonZoR>(std::vector<caf::Point>{
    {-50.0f, -50.0f}, {1050.0f, -50.0f}, {1050.0f, 50.0f}, {-50.0f, 50.0f}
  });
  auto rand = CreateObject<UniformRandomVariable>();

  for (const auto& entry : vehicleLifetime) {
    const uint32_t traceId = entry.first;
    const double enter = std::max(0.0, entry.second.first);
    const double leave = std::min(simStop, entry.second.second);
    if (leave <= enter) {
      continue;
    }

    Ptr<Node> node = vehicleNodes.Get(traceId);
    if (node == nullptr) {
      continue;
    }

    Ptr<caf::Context> context = node->GetObject<caf::Context>();
    if (context) {
      context->SetNodeStatus(caf::NODE_STATUS_INACTIVE);
    }
    Simulator::Schedule(Seconds(enter), &SetNodeStatus, node, caf::NODE_STATUS_ACTIVE);
    Simulator::Schedule(Seconds(leave), &SetNodeStatus, node, caf::NODE_STATUS_INACTIVE);

    ndn::AppHelper alertConsumer("ns3::ndn::AlertConsumer");
    alertConsumer.SetAttribute("StartTime", TimeValue(Seconds(enter)));
    alertConsumer.SetAttribute("StopTime", TimeValue(Seconds(leave)));
    alertConsumer.SetAttribute("Prefix", StringValue("/alert/emergency/veh"));
    alertConsumer.SetAttribute("LifeTime", StringValue("120s"));
    alertConsumer.Install(node);

    ndn::AppHelper helloConsumer("ns3::ndn::HelloConsumer");
    helloConsumer.SetAttribute("StartTime", TimeValue(Seconds(enter)));
    helloConsumer.SetAttribute("StopTime", TimeValue(Seconds(leave)));
    helloConsumer.SetAttribute("Prefix", StringValue("/alert/hello/rsu"));
    helloConsumer.SetAttribute("LifeTime", TimeValue(MilliSeconds(410)));
    helloConsumer.Install(node);

    const double sendStart = enter + 2.0;
    const double sendEnd = leave - 2.0;
    if (sendEnd > sendStart) {
      const double sendTime = rand->GetValue(sendStart, sendEnd);
      ndn::AppHelper producer("ns3::ndn::RandomAlertProducer");
      producer.SetAttribute("StartTime", TimeValue(Seconds(sendTime)));
      producer.SetAttribute("StopTime", TimeValue(Seconds(leave)));
      producer.SetAttribute("Prefix", StringValue(
          "/alert/emergency/veh/" + std::to_string(node->GetId())));
      producer.SetAttribute("Interval", StringValue("0s"));
      producer.SetAttribute("PayloadSize", UintegerValue(64));
      producer.SetAttribute("Threshold", DoubleValue(alertProbability));
      ApplicationContainer applications = producer.Install(node);
      DynamicCast<ndn::RandomAlertProducer>(applications.Get(0))->SetZoR(zor);
    }
  }

  std::unique_ptr<ndn::Scene1Trace> trace;
  if (!alertTraceFile.empty()) {
    trace = std::make_unique<ndn::Scene1Trace>(alertTraceFile);
    if (!trace->IsOpen()) {
      std::cerr << "Cannot open alert trace file: " << alertTraceFile << std::endl;
      return 1;
    }

    for (uint32_t i = 0; i < NodeList::GetNNodes(); ++i) {
      Ptr<Node> node = NodeList::GetNode(i);
      if (Ptr<caf::Context> context = node->GetObject<caf::Context>()) {
        context->TraceConnectWithoutContext(
            "AlertIncoming", MakeCallback(&ndn::Scene1Trace::OnIncoming, trace.get()));
        context->TraceConnectWithoutContext(
            "AlertDuplicate", MakeCallback(&ndn::Scene1Trace::OnDuplicate, trace.get()));
        context->TraceConnectWithoutContext(
            "AlertOutgoing", MakeCallback(&ndn::Scene1Trace::OnOutgoing, trace.get()));
      }

      for (uint32_t j = 0; j < node->GetNApplications(); ++j) {
        Ptr<Application> app = node->GetApplication(j);
        app->TraceConnectWithoutContext(
            "AlertSent", MakeCallback(&ndn::Scene1Trace::OnSend, trace.get()));
        app->TraceConnectWithoutContext(
            "ReceivedDatas", MakeCallback(&ndn::Scene1Trace::OnReceive, trace.get()));
      }
    }

    const std::string txPath =
        "/NodeList/*/DeviceList/*/$ns3::WifiNetDevice/Phy/$ns3::WifiPhy/PhyTxBegin";
    const std::string rxBeginPath =
        "/NodeList/*/DeviceList/*/$ns3::WifiNetDevice/Phy/$ns3::WifiPhy/PhyRxBegin";
    const std::string rxEndPath =
        "/NodeList/*/DeviceList/*/$ns3::WifiNetDevice/Phy/$ns3::WifiPhy/PhyRxEnd";
    const std::string rxDropPath =
        "/NodeList/*/DeviceList/*/$ns3::WifiNetDevice/Phy/$ns3::WifiPhy/PhyRxDrop";
    if (!Config::ConnectFailSafe(txPath, MakeCallback(&ndn::Scene1Trace::OnPhyTxBegin, trace.get()))) {
      NS_FATAL_ERROR("Missing PHY trace path: " << txPath);
    }
    if (!Config::ConnectFailSafe(rxBeginPath, MakeCallback(&ndn::Scene1Trace::OnPhyRxBegin, trace.get()))) {
      NS_FATAL_ERROR("Missing PHY trace path: " << rxBeginPath);
    }
    if (!Config::ConnectFailSafe(rxEndPath, MakeCallback(&ndn::Scene1Trace::OnPhyRxEnd, trace.get()))) {
      NS_FATAL_ERROR("Missing PHY trace path: " << rxEndPath);
    }
    if (!Config::ConnectFailSafe(rxDropPath, MakeCallback(&ndn::Scene1Trace::OnPhyRxDrop, trace.get()))) {
      NS_FATAL_ERROR("Missing PHY trace path: " << rxDropPath);
    }
  }

  // ----------------------------------------------------------------
  // NetAnim
  // ----------------------------------------------------------------
  AnimationInterface anim(animFile);
  setNodesColor(anim, vehicleNodes, 255, 0, 0); // vehicles: red
  setNodesColor(anim, rsuNodes, 0, 0, 255);     // RSUs: blue

  Simulator::Stop(Seconds(simStop));
  Simulator::Run();
  Simulator::Destroy();

  return 0;
}

} // namespace ns3

int
main (int argc, char *argv[])
{
  return ns3::main(argc, argv);
}
