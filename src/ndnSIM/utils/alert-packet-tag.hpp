#ifndef NDN_ALERT_PACKET_TAG_HPP
#define NDN_ALERT_PACKET_TAG_HPP

#include "ns3/tag.h"

#include <string>

namespace ns3 {
namespace ndn {

class AlertPacketTag : public Tag {
public:
  static TypeId GetTypeId();
  TypeId GetInstanceTypeId() const override;

  uint32_t GetSerializedSize() const override;
  void Serialize(TagBuffer i) const override;
  void Deserialize(TagBuffer i) override;
  void Print(std::ostream& os) const override;

  void SetName(const std::string& name) { m_name = name; }
  const std::string& GetName() const { return m_name; }

private:
  std::string m_name;
};

} // namespace ndn
} // namespace ns3

#endif // NDN_ALERT_PACKET_TAG_HPP
