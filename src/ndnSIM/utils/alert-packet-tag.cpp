#include "alert-packet-tag.hpp"

#include "ns3/log.h"

namespace ns3 {
namespace ndn {

NS_OBJECT_ENSURE_REGISTERED(AlertPacketTag);

TypeId
AlertPacketTag::GetTypeId()
{
  static TypeId tid = TypeId("ns3::ndn::AlertPacketTag")
    .SetParent<Tag>()
    .SetGroupName("Ndn")
    .AddConstructor<AlertPacketTag>();
  return tid;
}

TypeId
AlertPacketTag::GetInstanceTypeId() const
{
  return GetTypeId();
}

uint32_t
AlertPacketTag::GetSerializedSize() const
{
  return sizeof(uint32_t) + m_name.size();
}

void
AlertPacketTag::Serialize(TagBuffer i) const
{
  i.WriteU32(static_cast<uint32_t>(m_name.size()));
  for (char c : m_name) {
    i.WriteU8(static_cast<uint8_t>(c));
  }
}

void
AlertPacketTag::Deserialize(TagBuffer i)
{
  uint32_t length = i.ReadU32();
  m_name.resize(length);
  for (uint32_t index = 0; index < length; ++index) {
    m_name[index] = static_cast<char>(i.ReadU8());
  }
}

void
AlertPacketTag::Print(std::ostream& os) const
{
  os << m_name;
}

} // namespace ndn
} // namespace ns3
