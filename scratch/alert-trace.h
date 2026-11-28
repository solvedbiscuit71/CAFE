#ifndef ALERT_TRACE_H
#define ALERT_TRACE_H

#include "apps/ndn-app.hpp"
#include "ns3/ndnSIM/model/ndn-common.hpp"
#include "ns3/simulator.h"

#include <fstream>
#include <iomanip>
#include <string>

namespace ns3 {
namespace ndn {

class AlertTrace
{
public:
  explicit AlertTrace(const std::string& path)
    : m_out(path)
  {
    m_out << std::fixed << std::setprecision(9);
  }

  bool IsOpen() const { return m_out.is_open(); }

  void OnSend(Ptr<App> app, shared_ptr<const Data> data, uint32_t vehCount)
  {
    if (IsEmergency(data->getName())) {
      Write("send", app->GetNode()->GetId(), data->getName(), vehCount);
    }
  }

  void OnReceive(shared_ptr<const Data> data, Ptr<App> app, shared_ptr<Face>)
  {
    if (IsEmergency(data->getName())) {
      Write("recv", app->GetNode()->GetId(), data->getName(), 0);
    }
  }

  void OnIncoming(uint32_t nodeId, const Name& name)
  {
    if (IsEmergency(name)) {
      Write("in", nodeId, name, 0);
    }
  }

  void OnDuplicate(uint32_t nodeId, const Name& name)
  {
    if (IsEmergency(name)) {
      Write("dup", nodeId, name, 0);
    }
  }

private:
  static bool IsEmergency(const Name& name)
  {
    static const Name prefix("/alert/emergency/veh");
    return name.size() >= prefix.size() && name.getPrefix(prefix.size()) == prefix;
  }

  void Write(const char* event, uint32_t nodeId, const Name& name, uint32_t vehCount)
  {
    m_out << event << ',' << Simulator::Now().GetSeconds() << ',' << nodeId << ','
          << name.toUri() << ',' << vehCount << '\n';
  }

  std::ofstream m_out;
};

} // namespace ndn
} // namespace ns3

#endif // ALERT_TRACE_H
