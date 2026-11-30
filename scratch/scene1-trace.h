#ifndef SCENE1_TRACE_H
#define SCENE1_TRACE_H

#include "ns3/ndnSIM/utils/alert-packet-tag.hpp"
#include "model/caf-context.hpp"
#include "ns3/wifi-phy.h"
#include "ns3/wifi-phy-common.h"
#include "ns3/node-list.h"
#include "ns3/mobility-model.h"
#include "apps/ndn-app.hpp"
#include "model/ndn-common.hpp"
#include "ns3/simulator.h"

#include <cstdint>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>

namespace ns3 {
namespace ndn {

class Scene1Trace
{
public:
  explicit Scene1Trace(const std::string& path)
    : m_out(path)
  {
    if (m_out.is_open()) {
      m_out << "event,time,node,type,status,face,name,size,reason,veh_count,x,y,egress_type\n";
    }
  }

  bool IsOpen() const { return m_out.is_open(); }

  void OnSend(Ptr<App> app, shared_ptr<const Data> data, uint32_t vehCount)
  {
    if (IsEmergency(data->getName())) {
      Write("send", app->GetNode()->GetId(), data->getName().toUri(), 0, "", vehCount);
    }
  }

  void OnReceive(shared_ptr<const Data> data, Ptr<App> app, shared_ptr<Face>)
  {
    if (IsEmergency(data->getName())) {
      Write("recv", app->GetNode()->GetId(), data->getName().toUri());
    }
  }

  void OnIncoming(uint32_t nodeId, const Name& name)
  {
    if (IsEmergency(name)) {
      Write("in", nodeId, name.toUri());
    }
  }

  void OnDuplicate(uint32_t nodeId, const Name& name)
  {
    if (IsEmergency(name)) {
      Write("dup", nodeId, name.toUri());
    }
  }

  void OnOutgoing(uint32_t nodeId, const Name& name, uint64_t faceId, caf::NodeType)
  {
    if (IsEmergency(name)) {
      Write("out", nodeId, name.toUri(), 0, "", 0, faceId, EgressTypeOf(nodeId, faceId));
    }
  }

  void OnPhyTxBegin(std::string context, Ptr<const Packet> packet, double)
  {
    WritePhy("tx", context, packet);
  }

  void OnPhyRxBegin(std::string context, Ptr<const Packet> packet, RxPowerWattPerChannelBand)
  {
    WritePhy("rxbegin", context, packet);
  }

  void OnPhyRxEnd(std::string context, Ptr<const Packet> packet)
  {
    WritePhy("rxend", context, packet);
  }

  void OnPhyRxDrop(std::string context, Ptr<const Packet> packet, WifiPhyRxfailureReason reason)
  {
    std::ostringstream reasonText;
    reasonText << reason;
    WritePhy("rxdrop", context, packet, reasonText.str());
  }

private:
  static bool IsEmergency(const Name& name)
  {
    static const Name prefix("/alert/emergency/veh");
    return name.size() >= prefix.size() && name.getPrefix(prefix.size()) == prefix;
  }

  static uint32_t NodeIdFromContext(const std::string& context)
  {
    const std::string marker = "/NodeList/";
    const size_t markerPos = context.find(marker);
    if (markerPos == std::string::npos) {
      return 0;
    }

    const size_t start = markerPos + marker.size();
    const size_t end = context.find('/', start);
    if (end == std::string::npos || end == start) {
      return 0;
    }

    try {
      size_t consumed = 0;
      const unsigned long value = std::stoul(context.substr(start, end - start), &consumed);
      if (consumed != end - start || value > std::numeric_limits<uint32_t>::max()) {
        return 0;
      }
      return static_cast<uint32_t>(value);
    }
    catch (const std::exception&) {
      return 0;
    }
  }

  static int NodeTypeOf(uint32_t nodeId)
  {
    Ptr<Node> node = NodeList::GetNode(nodeId);
    Ptr<caf::Context> context = node ? node->GetObject<caf::Context>() : nullptr;
    return context ? static_cast<int>(context->GetNodeType()) : 0;
  }

  static int NodeStatusOf(uint32_t nodeId)
  {
    Ptr<Node> node = NodeList::GetNode(nodeId);
    Ptr<caf::Context> context = node ? node->GetObject<caf::Context>() : nullptr;
    return context ? static_cast<int>(context->GetNodeStatus()) : 0;
  }

  static Vector PositionOf(uint32_t nodeId)
  {
    Ptr<Node> node = NodeList::GetNode(nodeId);
    Ptr<MobilityModel> mobility = node ? node->GetObject<MobilityModel>() : nullptr;
    return mobility ? mobility->GetPosition() : Vector(0.0, 0.0, 0.0);
  }

  static const char* EgressTypeOf(uint32_t nodeId, uint64_t faceId)
  {
    Ptr<Node> node = NodeList::GetNode(nodeId);
    Ptr<caf::Context> context = node ? node->GetObject<caf::Context>() : nullptr;
    if (!context) {
      return "unknown";
    }

    const std::string faceContext = context->GetContextFor(faceId);
    if (faceContext.compare(0, 4, "P2P(") == 0) {
      return "p2p";
    }
    if (faceContext == caf::Context::V2I_FACE) {
      return "v2i";
    }
    if (faceContext == caf::Context::V2V_FACE) {
      return "v2v";
    }
    if (faceContext == caf::Context::V2X_FACE) {
      return "v2x";
    }
    return "other";
  }

  void WritePhy(const char* event, const std::string& context, Ptr<const Packet> packet,
                const std::string& reason = "")
  {
    AlertPacketTag tag;
    if (packet && packet->PeekPacketTag(tag)) {
      Write(event, NodeIdFromContext(context), tag.GetName(), packet->GetSize(), reason);
    }
  }

  void Write(const char* event, uint32_t nodeId, const std::string& name,
             uint32_t size = 0, const std::string& reason = "", uint32_t vehCount = 0,
             uint64_t faceId = 0, const char* egressType = "")
  {
    const Vector position = PositionOf(nodeId);
    m_out << event << ',' << std::fixed << std::setprecision(9)
          << Simulator::Now().GetSeconds() << ',' << nodeId << ',' << NodeTypeOf(nodeId) << ','
          << NodeStatusOf(nodeId) << ',' << faceId << ',' << name << ',' << size << ','
          << reason << ',' << vehCount << ',' << std::fixed << std::setprecision(3)
          << position.x << ',' << position.y << ',' << egressType << '\n';
  }

  std::ofstream m_out;
};

} // namespace ndn
} // namespace ns3

#endif // SCENE1_TRACE_H
