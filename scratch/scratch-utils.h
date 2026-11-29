#ifndef SCRATCH_UTILS_H
#define SCRATCH_UTILS_H

#include "ns3/constant-position-mobility-model.h"
#include "ns3/node-container.h"
#include "ns3/ns2-mobility-helper.h"
#include "ns3/string.h"
#include "ns3/wifi-module.h"
#include "ns3/config.h"
#include "ns3/fatal-error.h"
#include "model/caf-context.hpp"
#include "ns3/netanim-module.h"

namespace ns3 {

inline void
SetupWifiNetDevice (const NodeContainer &nodes, bool benchmarkStreams = false)
{
  // 1. Setup Wireless Channel and Physical Layer
  YansWifiPhyHelper wifiPhy;
  YansWifiChannelHelper wifiChannel = YansWifiChannelHelper::Default ();
  wifiPhy.SetChannel (wifiChannel.Create ());

  // 2. Setup WiFi MAC and Standard
  WifiHelper wifi;
  wifi.SetStandard (WIFI_STANDARD_80211p);
  wifi.SetRemoteStationManager ("ns3::ConstantRateWifiManager",
                                "DataMode", StringValue ("OfdmRate6Mbps"),
                                "ControlMode", StringValue ("OfdmRate6Mbps"));

  WifiMacHelper wifiMac;
  wifiMac.SetType ("ns3::AdhocWifiMac");

  // 3. Install WiFi on Nodes
  for (auto it = nodes.Begin(); it != nodes.End(); ++it) {
    auto node = *it;
    Ptr<caf::Context> ctx = node->GetObject<caf::Context>();
    if (ctx && ctx->GetNodeStatus() == caf::NODE_STATUS_ACTIVE) {
      NetDeviceContainer devices = wifi.Install (wifiPhy, wifiMac, node);
      if (benchmarkStreams) {
        NS_ABORT_MSG_IF(node->GetId() >= 100000, "Benchmark node ID exceeds reserved RNG stream range");
        int64_t assigned = wifi.AssignStreams(devices, 10000000 + 1024 * node->GetId());
        NS_ABORT_MSG_IF(assigned > 1024, "Wi-Fi device consumed more than 1024 benchmark RNG streams");
      }
    }
  }
}

inline void
SetDefaultP2PConfig ()
{
  // setting default parameters for PointToPoint links and channels (Fast Ethernet)
  Config::SetDefault ("ns3::PointToPointNetDevice::DataRate", StringValue ("100Mbps"));
}

using NodeLifetime = std::map<uint32_t, std::pair<double, double>>;

inline void
ParseMobilityTrace (const std::string &traceFile, uint32_t &numNodes, NodeLifetime &nodeLifetime,
                    double &duration)
{
  double time = 0.0;
  uint32_t nodeId;
  std::ifstream file (traceFile);
  std::string line;

  std::map<uint32_t, double> firstSeen;
  std::map<uint32_t, double> lastSeen;

  while (std::getline (file, line))
    {
      if (line.find ("$node_(") != std::string::npos)
        {

          if (sscanf (line.c_str (), "$ns_ at %lf \"$node_(%u)", &time, &nodeId) == 2)
            {
              if (firstSeen.find (nodeId) == firstSeen.end ())
                {
                  firstSeen[nodeId] = time;
                }
              lastSeen[nodeId] = time;
            }
        }
    }

  for (auto const &[nodeId, stopTime] : lastSeen)
    {
      nodeLifetime[nodeId] = {firstSeen[nodeId], stopTime};
    }

  duration = time;
  numNodes = nodeLifetime.size ();

  std::cout << "Parsed mobility trace. Found " << numNodes << " nodes." << std::endl;
}

inline NodeContainer
createNodeWith (uint32_t numMobilityNodes, std::string traceFile)
{
  NodeContainer nodes;
  nodes.Create (numMobilityNodes);

  // Create Ns2MobilityHelper with the specified trace log file as parameter
  Ns2MobilityHelper mobilityHelper = Ns2MobilityHelper (traceFile);
  mobilityHelper.Install (nodes.Begin (), nodes.End ());
  return nodes;
}

inline NodeContainer
createNodeAt (uint32_t numRSUNodes, std::vector<Vector> &positions)
{
  NodeContainer nodes;
  for (const auto &pos : positions)
    {
      // Create a new node for the RSU
      Ptr<Node> node = CreateObject<Node> ();
      nodes.Add (node);

      // Install a static mobility model on the RSU node
      Ptr<MobilityModel> mobility = node->GetObject<MobilityModel> ();
      if (!mobility)
        {
          // If the node doesn't have a mobility model, add one
          Ptr<ConstantPositionMobilityModel> positionModel =
              CreateObject<ConstantPositionMobilityModel> ();
          node->AggregateObject (positionModel);
          mobility = positionModel;
        }

      // Set the position of the RSU
      mobility->SetPosition (pos);
    }
  return nodes;
}

inline void
setNodesColor (AnimationInterface &anim, const NodeContainer &nodes, uint8_t red, uint8_t green,
               uint8_t blue)
{
  for (uint32_t i = 0; i < nodes.GetN (); ++i)
    {
      uint32_t nodeId = nodes.Get (i)->GetId ();
      anim.UpdateNodeColor (nodeId, red, green, blue);
    }
}

inline void
setNodeColor (AnimationInterface &anim, Ptr<Node> node, uint8_t red, uint8_t green, uint8_t blue)
{
  uint32_t nodeId = node->GetId ();
  anim.UpdateNodeColor (nodeId, red, green, blue);
}

} // namespace ns3

#endif