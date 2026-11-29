#ifndef ALERT_TRACE_COMPARE_H
#define ALERT_TRACE_COMPARE_H

#include "apps/ndn-app.hpp"
#include "model/caf-alert-names.hpp"
#include "model/caf-context.hpp"
#include "model/caf-zor.hpp"
#include "model/ndn-wifi-net-device-transport.hpp"
#include "scratch-utils.h"
#include "ns3/mobility-model.h"
#include "ns3/simulator.h"

#include <fstream>
#include <iomanip>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace ns3 {
namespace ndn {

class AlertTraceCompare
{
public:
  AlertTraceCompare(const std::string& path, const NodeContainer& vehicles,
                    const NodeLifetime& lifetimes, const NodeContainer& rsus,
                    const std::vector<bool>& rsuActive, std::shared_ptr<caf::ZoR> zor)
    : m_out(path)
    , m_vehicles(vehicles)
    , m_lifetimes(lifetimes)
    , m_zor(std::move(zor))
  {
    m_out << std::fixed << std::setprecision(9);
    if (m_out.is_open()) {
      for (uint32_t i = 0; i < rsus.GetN(); ++i) {
        if (i < rsuActive.size() && rsuActive[i]) {
          Write("rsu_active", rsus.Get(i)->GetId(), "-", 0);
        }
      }
    }
  }

  bool IsOpen() const { return m_out.is_open(); }

  void OnSend(Ptr<App> app, shared_ptr<const Data> data, uint32_t vehCount)
  {
    if (!IsEmergency(data->getName()))
      return;
    const uint32_t sourceId = app->GetNode()->GetId();
    Write("send", sourceId, data->getName().toUri(), vehCount);
    const double now = Simulator::Now().GetSeconds();
    for (uint32_t i = 0; i < m_vehicles.GetN(); ++i) {
      Ptr<Node> node = m_vehicles.Get(i);
      if (node->GetId() == sourceId)
        continue;
      auto life = m_lifetimes.find(i);
      if (life == m_lifetimes.end() || now < life->second.first || now > life->second.second)
        continue;
      Ptr<caf::Context> ctx = node->GetObject<caf::Context>();
      Ptr<MobilityModel> mobility = node->GetObject<MobilityModel>();
      if (!ctx || ctx->GetNodeStatus() != caf::NODE_STATUS_ACTIVE || !mobility)
        continue;
      Vector position = mobility->GetPosition();
      if (m_zor->contains(caf::Point{static_cast<float>(position.x), static_cast<float>(position.y)})) {
        Write("target", node->GetId(), data->getName().toUri(), 0);
      }
    }
  }

  void OnReceive(shared_ptr<const Data> data, Ptr<App> app, shared_ptr<Face>)
  {
    if (IsEmergency(data->getName()))
      Write("recv", app->GetNode()->GetId(), data->getName().toUri(), 0);
  }

  void OnIncoming(uint32_t nodeId, const Name& name)
  {
    if (IsEmergency(name))
      Write("in", nodeId, name.toUri(), 0);
  }

  void OnDuplicate(uint32_t nodeId, const Name& name)
  {
    if (IsEmergency(name))
      Write("dup", nodeId, name.toUri(), 0);
  }

  static void OnIncomingData(AlertTraceCompare* self, uint32_t nodeId,
                             const Data& data, const Face& face)
  {
    if (!IsEmergency(data.getName()) || face.getScope() != ::ndn::nfd::FACE_SCOPE_NON_LOCAL)
      return;
    Ptr<Node> node = NodeList::GetNode(nodeId);
    Ptr<caf::Context> ctx = node ? node->GetObject<caf::Context>() : nullptr;
    if (ctx && ctx->GetNodeType() == caf::NODE_TYPE_VEHICLE)
      self->Write("rx", nodeId, data.getName().toUri(), 0);
  }

  static void OnOutgoingData(AlertTraceCompare* self, uint32_t nodeId,
                             const Data& data, const Face& face)
  {
    if (face.getScope() != ::ndn::nfd::FACE_SCOPE_NON_LOCAL)
      return;
    if (IsEmergency(data.getName())) {
      self->Write(IsWifi(face) ? "tx_data_wifi" : "tx_data_wired", nodeId,
                  data.getName().toUri(), data.wireEncode().size());
    }
    else if (IsHello(data.getName()) && IsWifi(face)) {
      self->Write("tx_hello_wifi", nodeId, data.getName().toUri(), data.wireEncode().size());
    }
  }

  static void OnOutgoingInterest(AlertTraceCompare* self, uint32_t nodeId,
                                 const Interest& interest, const Face& face)
  {
    if (IsBeacon(interest.getName()) && IsWifi(face)) {
      self->Write("tx_beacon_wifi", nodeId, interest.getName().toUri(),
                  interest.wireEncode().size());
    }
  }

private:
  static bool HasPrefix(const Name& name, const Name& prefix)
  {
    return name.size() >= prefix.size() && name.getPrefix(prefix.size()) == prefix;
  }

  static bool IsEmergency(const Name& name)
  {
    return HasPrefix(name, caf::EmergencyAlertPrefix());
  }

  static bool IsBeacon(const Name& name)
  {
    return HasPrefix(name, caf::PushBeaconPrefix());
  }

  static bool IsHello(const Name& name)
  {
    static const Name prefix("/alert/hello/rsu");
    return HasPrefix(name, prefix);
  }

  static bool IsWifi(const Face& face)
  {
    return dynamic_cast<const WifiNetDeviceTransport*>(face.getTransport()) != nullptr;
  }

  void Write(const char* event, uint32_t nodeId, const std::string& name, uint64_t value)
  {
    m_out << event << ',' << Simulator::Now().GetSeconds() << ',' << nodeId << ','
          << name << ',' << value << '\n';
  }

private:
  std::ofstream m_out;
  NodeContainer m_vehicles;
  NodeLifetime m_lifetimes;
  std::shared_ptr<caf::ZoR> m_zor;
};

} // namespace ndn
} // namespace ns3

#endif // ALERT_TRACE_COMPARE_H
