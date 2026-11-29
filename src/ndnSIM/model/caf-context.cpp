/* -*- Mode:C++; c-file-style:"gnu"; indent-tabs-mode:nil; -*- */
/**
 * Copyright (c) 2011-2015  Regents of the University of California.
 *
 * This file is part of ndnSIM. See AUTHORS for complete list of ndnSIM authors and
 * contributors.
 *
 * ndnSIM is free software: you can redistribute it and/or modify it under the terms
 * of the GNU General Public License as published by the Free Software Foundation,
 * either version 3 of the License, or (at your option) any later version.
 *
 * ndnSIM is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY;
 * without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
 * PURPOSE.  See the GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along with
 * ndnSIM, e.g., in COPYING.md file.  If not, see <http://www.gnu.org/licenses/>.
 **/

#include "caf-context.hpp"

#include "face/face-common.hpp"
#include "ns3/log.h"
#include "ns3/mac48-address.h"

NS_LOG_COMPONENT_DEFINE("caf.Context");

namespace ns3 {
namespace caf {

bool
AlertStore::IsDuplicate(const ndn::Name& name) {
  return m_lookup.find(name) != m_lookup.end();
}

bool
AlertStore::InsertOrUpdate(const Entry& entry) {
  auto it = m_lookup.find(entry.name);

  if (it != m_lookup.end()) {
    // Move the existing element from its current position to the front.
    m_order.splice(m_order.begin(), m_order, it->second);
    
    return false;
  }

  m_order.push_front(entry);
  m_lookup[entry.name] = m_order.begin();

  if (m_lookup.size() > m_maxSize) {
    evictOldest();
  }

  return true;
}

AlertStore::Entry*
AlertStore::Get(const ndn::Name &name)
{
  auto it = m_lookup.find(name);

  if (it != m_lookup.end()) {
    return &*it->second;
  }
  return nullptr;
}

void 
AlertStore::evictOldest() {
  if (m_order.empty()) return;

  const Entry& oldest = m_order.back();
  
  m_lookup.erase(oldest.name);
  m_order.pop_back();
} 

void 
DeferredRegistry::Register(const ndn::Name& name, const ns3::EventId& id)
{
  m_pendingEvents[name] = id;
}

bool 
DeferredRegistry::IsRegistered(const ndn::Name& name)
{
  return m_pendingEvents.find(name) != m_pendingEvents.end();
}

void 
DeferredRegistry::Cancel(const ndn::Name& name)
{
  auto it = m_pendingEvents.find(name);
  if (it != m_pendingEvents.end()) {
    ns3::Simulator::Cancel(it->second);
    m_pendingEvents.erase(it);
  }
}

void 
DeferredRegistry::Complete(const ndn::Name& name)
{
  auto it = m_pendingEvents.find(name);
  if (it != m_pendingEvents.end()) {
    m_pendingEvents.erase(it);
  }
}

namespace {
ForwardingMode g_forwardingMode = FORWARDING_GEOBROADCAST;
}

void
SetForwardingMode(ForwardingMode mode)
{
  g_forwardingMode = mode;
}

ForwardingMode
GetForwardingMode()
{
  return g_forwardingMode;
}

TypeId 
Context::GetTypeId(void)
{
  static TypeId tid = TypeId("caf::Context")
    .SetGroupName("Caf")
    .SetParent<Object>()
    .AddTraceSource("AlertIncoming", "Emergency alert entering the CAF forwarder",
                    MakeTraceSourceAccessor(&Context::m_alertIncoming),
                    "ns3::caf::Context::AlertTraceCallback")
    .AddTraceSource("AlertDuplicate", "Duplicate emergency alert dropped by the CAF forwarder",
                    MakeTraceSourceAccessor(&Context::m_alertDuplicate),
                    "ns3::caf::Context::AlertTraceCallback")
    .AddTraceSource("AlertOutgoing", "Emergency alert forwarded by the CAF forwarder",
                    MakeTraceSourceAccessor(&Context::m_alertOutgoing),
                    "ns3::caf::Context::AlertTraceCallback")
    .AddConstructor<Context>()
  ;
  return tid;
}

const std::string Context::V2V_FACE = "V2V";
const std::string Context::V2I_FACE = "V2I";
const std::string Context::V2X_FACE = "V2X";
const std::string Context::UNDEFINED_FACE = "UNDEFINED";

void
Context::SetFaceIdContext(nfd::face::FaceId faceId, std::string context)
{
  NS_LOG_DEBUG("Mapped faceId=" << faceId << " with context=" << context);
  m_faceContextMap.insert(FaceIdContextMap::value_type(faceId, context));
}

double
Context::GetDcnJitterMs(uint32_t nodeId, double lower, double upper)
{
  if (m_dcnJitter == nullptr) {
    m_dcnJitter = CreateObject<UniformRandomVariable>();
    m_dcnJitter->SetStream(1000000 + nodeId);
  }
  return m_dcnJitter->GetValue(lower, upper);
}

nfd::face::FaceId
Context::GetFaceIdFor(std::string context) const
{
  auto it = m_faceContextMap.right.find(context);
  if (it != m_faceContextMap.right.end()) {
    return it->second;
  }
  return 0;
}

std::string
Context::GetContextFor(nfd::face::FaceId faceId) const
{
  auto it = m_faceContextMap.left.find(faceId);
  if (it != m_faceContextMap.left.end()) {
    return it->second;
  }
  return UNDEFINED_FACE;
}

Graph*
Context::GetRoutingInfo()
{
  static Graph m_graph;
  return &m_graph;
}

NodePosition*
Context::GetPositionInfo()
{
  static NodePosition m_nodePositions;
  return &m_nodePositions;
}

void
setupContext(Ptr<Node> node, std::function<void(Ptr<Context>)> configCallback)
{
    Ptr<Context> ctx = node->GetObject<Context>();
    if (!ctx) {
      ctx = CreateObject<Context>();
      node->AggregateObject(ctx);
    }
    configCallback(ctx);
    NS_LOG_DEBUG("Configured context object on node ("<< node->GetId() <<")");
}

void
setupContext(NodeContainer container, 
                std::function<void(Ptr<Context>)> configCallback) 
{
  for (auto it = container.Begin(); it != container.End(); ++it) {
    setupContext(*it, configCallback);
  }
}

TypeId 
NodeTypeHeader::GetTypeId(void)
{
  static TypeId tid = TypeId("ns3::NodeTypeHeader")
    .SetParent<Header>()
    .SetGroupName("Caf")
    .AddConstructor<NodeTypeHeader>()
  ;
  return tid;
}

void 
NodeTypeHeader::Serialize(Buffer::Iterator start) const
{ 
  start.WriteU8(static_cast<uint8_t>(m_role)); 
}

uint32_t 
NodeTypeHeader::Deserialize(Buffer::Iterator start)
{
  m_role = static_cast<NodeType>(start.ReadU8());
  return 1;
}

const ns3::Address MulticastGroup::MULTICAST_V2V = ns3::Mac48Address("01:00:5e:00:17:aa");
const ns3::Address MulticastGroup::MULTICAST_V2I = ns3::Mac48Address("01:00:5e:00:17:ac");   
const ns3::Address MulticastGroup::MULTICAST_V2X = ns3::Mac48Address("01:00:5e:00:17:ae");

} // namespace caf
} // namespace ns3
