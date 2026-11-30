/* -*- Mode:C++; c-file-style:"gnu"; indent-tabs-mode:nil; -*- */
/*
 * Copyright (c) 2014-2021,  Regents of the University of California,
 *                           Arizona Board of Regents,
 *                           Colorado State University,
 *                           University Pierre & Marie Curie, Sorbonne University,
 *                           Washington University in St. Louis,
 *                           Beijing Institute of Technology,
 *                           The University of Memphis.
 *
 * This file is part of NFD (Named Data Networking Forwarding Daemon).
 * See AUTHORS.md for complete list of NFD authors and contributors.
 *
 * NFD is free software: you can redistribute it and/or modify it under the terms
 * of the GNU General Public License as published by the Free Software Foundation,
 * either version 3 of the License, or (at your option) any later version.
 *
 * NFD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY;
 * without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
 * PURPOSE.  See the GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along with
 * NFD, e.g., in COPYING.md file.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "core/common.hpp"
#include "face/face-endpoint.hpp"
#include "face/face.hpp"
#include "forwarder.hpp"

/**
 * ns3 namespace
 */
#include "lp/destination-nodes-tag.hpp"
#include "lp/sender-position-tag.hpp"
#include "lp/tags.hpp"
#include "ns3/nstime.h"
#include "ns3/simulator.h"
#include "ns3/node-list.h"
#include "ns3/node.h"
#include "ns3/mobility-model.h"
#include "ns3/vector.h"
#include "ns3/ptr.h"
#include "model/caf-context.hpp"
#include "model/caf-zor.hpp"
#include "model/caf-routing.hpp"
#include "model/caf-alert-names.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <tuple>

namespace nfd {

NS_LOG_COMPONENT_DEFINE("caf.Forwarder");

// @assume isAlert(data) == true
static std::unique_ptr<ns3::caf::ZoR>
extractZoR(const Data& data)
{
  int i;
  const auto& name = data.getName();
  for (i=name.size()-1; i>=0; --i) {
    if (name.get(i).isZoR()) {
      break;
    }
  }
  // has ZoR name component
  if (i != -1) {
    return name.get(i).toZoR();
  }
  return nullptr;
}

static ns3::caf::Point
convertToPoint(ns3::Vector v) {
  return ns3::caf::Point{static_cast<float>(v.x), static_cast<float>(v.y)};
}

static ns3::caf::Point
convertToPoint(std::tuple<double, double, double> v) {
  auto [x,y,z] = v;
  return ns3::caf::Point{static_cast<float>(x), static_cast<float>(y)};
}

static bool
checkInside(ns3::Ptr<ns3::Node> node, const ns3::caf::ZoR& zor)
{
  using namespace ns3;

  Ptr<MobilityModel> mobility = node->GetObject<MobilityModel>();
  if (mobility != nullptr) {
    Vector v = mobility->GetPosition();
    return zor.contains(convertToPoint(v));
  }
  return false;
}

static bool
parseEmergencyAlert(const Name& name, uint64_t& creationNs,
                    std::unique_ptr<ns3::caf::ZoR>& zor)
{
  const auto& prefix = ns3::caf::EmergencyAlertPrefix();
  if (!prefix.isPrefixOf(name) || name.size() != prefix.size() + 4) {
    return false;
  }

  try {
    // producer id is a decimal text component; Component::toNumber() only accepts
    // value lengths 1/2/4/8, so ids such as "100" would throw and be dropped
    const auto& producerId = name[prefix.size()];
    if (!producerId.isGeneric() || producerId.value_size() == 0 ||
        std::any_of(producerId.value_begin(), producerId.value_end(),
                    [] (uint8_t digit) { return digit < '0' || digit > '9'; })) {
      return false;
    }
    if (!name[prefix.size() + 1].isSequenceNumber() ||
        !name[prefix.size() + 2].isVersion() ||
        !name[prefix.size() + 3].isZoR()) {
      return false;
    }
    (void)name[prefix.size() + 1].toSequenceNumber();
    creationNs = name[prefix.size() + 2].toVersion();
    zor = name[prefix.size() + 3].toZoR();
  }
  catch (const std::exception&) {
    return false;
  }

  return zor != nullptr && zor->getType() != ns3::caf::NEIGHBOR;
}

static bool
isFinitePoint(const ns3::caf::Point& point)
{
  return std::isfinite(point.x) && std::isfinite(point.y);
}

template<typename Packet>
static void
SetSenderTags(Packet& packet, ns3::Ptr<ns3::Node> node, ns3::Ptr<ns3::caf::Context> ctx)
{
  using namespace ns3;
  packet.setTag(make_shared<lp::SenderTypeTag>(ctx->GetNodeType()));
  auto mobility = node->GetObject<MobilityModel>();
  if (mobility != nullptr) {
    Vector v = mobility->GetPosition();
    packet.setTag(make_shared<lp::SenderPositionTag>(std::make_tuple(v.x, v.y, v.z)));
  }
}

static ns3::caf::Point
getNodePosition(ns3::Ptr<ns3::Node> node)
{
  auto mobility = node->GetObject<ns3::MobilityModel>();
  if (mobility == nullptr) {
    return {std::numeric_limits<float>::quiet_NaN(),
            std::numeric_limits<float>::quiet_NaN()};
  }
  return convertToPoint(mobility->GetPosition());
}

bool
Forwarder::OnIncomingAlert(const Data& data, const FaceEndpoint& ingress)
{
  using namespace ns3;
  NFD_LOG_DEBUG("in=" << ingress.face.getId() << " alert=" << data.getName());

  // resolve the ns-3 Node and Context
  uint32_t nodeId = Simulator::GetContext();

  Ptr<Node> node = nullptr;
  Ptr<caf::Context> ctx = nullptr;

  if (nodeId != 0xffffffff) { 
    node = NodeList::GetNode(nodeId);
    if (node != nullptr) {
      ctx = node->GetObject<caf::Context>();
    }
  }

  // guard condition
  if (!node || !ctx) {
    NFD_LOG_DEBUG("in=" << ingress << " alert=" << data.getName() << " decision=drop since either node or ctx is nullptr");
    return false;
  }

  if (ctx->GetNodeStatus() != caf::NODE_STATUS_ACTIVE) {
    NFD_LOG_DEBUG("in=" << ingress << " alert=" << data.getName() << " decision=drop since node is inactive");
    return false;
  }

  const auto forwardingMode = caf::GetForwardingMode();
  if (forwardingMode == caf::FORWARDING_PUSH_VNDN &&
      caf::EmergencyAlertPrefix().isPrefixOf(data.getName())) {
    ctx->EmitAlertIncoming(node->GetId(), data.getName());
    uint64_t creationNs = 0;
    std::unique_ptr<caf::ZoR> emergencyZoR;
    if (!parseEmergencyAlert(data.getName(), creationNs, emergencyZoR)) {
      return false;
    }
    return HandlePushAlert(data, ingress, *emergencyZoR, creationNs, node, ctx);
  }

  ctx->EmitAlertIncoming(node->GetId(), data.getName());

  // extract ZoR
  auto zor = extractZoR(data);

  // if ZoR is nullptr, then alert is local scoped
  if (zor == nullptr) {
    NFD_LOG_DEBUG("in=" << ingress << " alert=" << data.getName() << " decision=drop since zor is nullptr");
    return true;
  }
  
  if (zor->getType() == caf::NEIGHBOR) {
    // from a NON_LOCAL face then don't forward
    if (ingress.face.getScope() == ::ndn::nfd::FACE_SCOPE_NON_LOCAL) {
      return true;
    }
    
    // from a LOCAL face then wants to forward alert to all next-hop neighbor
    // so forward to all NON_LOCAL faces
    for (auto& face: m_faceTable) {
      if (face.getScope() == ::ndn::nfd::FACE_SCOPE_NON_LOCAL) {
        this->OnOutgoingAlert(data, face, node, ctx);
      }
    }
    return false;
  }
  
  // ZoR is geo-graphic (circle, polygon, composite, ...)
  // delegate forwarding to node-specific handler
  switch (ctx->GetNodeType()) {
    case caf::NODE_TYPE_VEHICLE:
      return AlertVehicleHandler(data, ingress, *zor, node, ctx);
    case caf::NODE_TYPE_RSU:
      return AlertRsuHandler(data, ingress, *zor, node, ctx);
    case caf::NODE_TYPE_BACKBONE:
    case caf::NODE_TYPE_NONE:
      break;
  }

  // cancel further processing the alert packet
  return false;
}

void
Forwarder::OnIncomingPushBeacon(const Interest& interest, const FaceEndpoint& ingress)
{
  using namespace ns3;
  if (caf::GetForwardingMode() != caf::FORWARDING_PUSH_VNDN) {
    return;
  }

  Ptr<Node> node = nullptr;
  Ptr<caf::Context> ctx = nullptr;
  const uint32_t nodeId = Simulator::GetContext();
  if (nodeId != 0xffffffff) {
    node = NodeList::GetNode(nodeId);
    if (node != nullptr) {
      ctx = node->GetObject<caf::Context>();
    }
  }
  if (node == nullptr || ctx == nullptr ||
      ctx->GetNodeStatus() != caf::NODE_STATUS_ACTIVE ||
      (ctx->GetNodeType() != caf::NODE_TYPE_VEHICLE &&
       ctx->GetNodeType() != caf::NODE_TYPE_RSU) ||
      ctx->GetContextFor(ingress.face.getId()) != caf::Context::V2X_FACE ||
      ingress.face.getScope() != ::ndn::nfd::FACE_SCOPE_NON_LOCAL) {
    return;
  }

  const Name dataName = interest.getName().getSubName(caf::PushBeaconPrefix().size());
  uint64_t creationNs = 0;
  std::unique_ptr<caf::ZoR> zor;
  if (!parseEmergencyAlert(dataName, creationNs, zor)) {
    return;
  }
  auto* beaconStore = ctx->GetBeaconStore();
  if (beaconStore->IsDuplicate(interest.getName())) {
    return;
  }
  beaconStore->InsertOrUpdate({interest.getName(), caf::NODE_TYPE_NONE, caf::Point{}});
  if (ctx->GetAlertStore()->IsDuplicate(dataName)) {
    return;
  }

  auto synthetic = std::make_shared<Interest>(dataName);
  synthetic->setCanBePrefix(false);
  synthetic->setMustBeFresh(false);
  synthetic->setInterestLifetime(time::milliseconds(caf::pushBeaconLifetimeMs));
  auto [pitEntry, isNew] = m_pit.insert(*synthetic);
  if (pitEntry == nullptr || pitEntry->isSatisfied || pitEntry->hasInRecords()) {
    return;
  }
  if (isNew) {
    this->setExpiryTimer(pitEntry, time::milliseconds(caf::pushBeaconLifetimeMs));
  }
  pitEntry->insertOrUpdateOutRecord(ingress.face, *synthetic);

  if (ctx->GetNodeType() != caf::NODE_TYPE_VEHICLE || !interest.getHopLimit() ||
      *interest.getHopLimit() == 0) {
    return;
  }

  const auto nodePos = getNodePosition(node);
  if (!isFinitePoint(nodePos)) {
    return;
  }

  bool shouldRelay = zor->contains(nodePos);
  if (!shouldRelay) {
    auto senderPosTag = interest.getTag<lp::SenderPositionTag>();
    if (senderPosTag == nullptr) {
      return;
    }
    const auto senderPos = convertToPoint(senderPosTag->getPos());
    if (!isFinitePoint(senderPos) || zor->contains(senderPos)) {
      return;
    }
    shouldRelay = zor->distanceToBoundary(nodePos) < zor->distanceToBoundary(senderPos);
  }
  if (!shouldRelay) {
    return;
  }

  const auto v2xId = ctx->GetFaceIdFor(caf::Context::V2X_FACE);
  Face* v2xFace = v2xId == 0 ? nullptr : m_faceTable.get(v2xId);
  if (v2xFace == nullptr) {
    return;
  }
  auto relayInterest = std::make_shared<Interest>(interest);
  SetSenderTags(*relayInterest, node, ctx);
  auto [relayPitEntry, isRelayPitNew] = m_pit.insert(*relayInterest);
  if (relayPitEntry == nullptr || relayPitEntry->isSatisfied || relayPitEntry->hasInRecords()) {
    return;
  }
  if (isRelayPitNew) {
    this->setExpiryTimer(relayPitEntry, time::milliseconds(caf::pushBeaconLifetimeMs));
  }
  this->onOutgoingInterest(*relayInterest, *v2xFace, relayPitEntry);
}

void
Forwarder::DeferredPushData(shared_ptr<const Data> data, shared_ptr<Face> egress,
                            ns3::Ptr<ns3::Node> node, ns3::Ptr<ns3::caf::Context> ctx)
{
  using namespace ns3;
  if (data == nullptr || egress == nullptr || node == nullptr || ctx == nullptr) {
    return;
  }
  ctx->GetDeferredRegistry()->Complete(data->getName());
  uint64_t creationNs = 0;
  std::unique_ptr<caf::ZoR> zor;
  const auto nowNs = static_cast<uint64_t>(Simulator::Now().GetNanoSeconds());
  if (!parseEmergencyAlert(data->getName(), creationNs, zor) ||
      creationNs > nowNs || nowNs - creationNs >= uint64_t(caf::pushDataMaxAgeMs) * 1000000ULL ||
      ctx->GetNodeStatus() != caf::NODE_STATUS_ACTIVE ||
      ctx->GetContextFor(egress->getId()) != caf::Context::V2X_FACE) {
    return;
  }
  this->OnOutgoingAlert(*data, *egress, node, ctx);
}

bool
Forwarder::HandlePushAlert(const Data& data, const FaceEndpoint& ingress,
                           const ns3::caf::ZoR& zor, uint64_t creationNs,
                           ns3::Ptr<ns3::Node> node,
                           ns3::Ptr<ns3::caf::Context> ctx)
{
  using namespace ns3;
  const Name& name = data.getName();
  if (node == nullptr || ctx == nullptr || ctx->GetNodeStatus() != caf::NODE_STATUS_ACTIVE) {
    return false;
  }
  if (ingress.face.getScope() == ::ndn::nfd::FACE_SCOPE_LOCAL) {
    if (ctx->GetNodeType() != caf::NODE_TYPE_VEHICLE) {
      return false;
    }
    const auto nodePos = getNodePosition(node);
    if (!isFinitePoint(nodePos)) {
      return false;
    }
    const auto v2xId = ctx->GetFaceIdFor(caf::Context::V2X_FACE);
    Face* v2xFace = v2xId == 0 ? nullptr : m_faceTable.get(v2xId);
    auto* alertStore = ctx->GetAlertStore();
    if (v2xFace == nullptr ||
        !alertStore->InsertOrUpdate({name, caf::NODE_TYPE_VEHICLE, nodePos})) {
      return false;
    }

    Name beaconName = caf::PushBeaconPrefix();
    beaconName.append(name);
    Interest beacon(beaconName);
    beacon.setCanBePrefix(false);
    beacon.setMustBeFresh(false);
    beacon.setInterestLifetime(time::milliseconds(caf::pushBeaconLifetimeMs));
    beacon.setHopLimit(caf::pushBeaconHopLimit);
    SetSenderTags(beacon, node, ctx);
    v2xFace->sendInterest(beacon);
    ++m_counters.nOutInterests;

    Simulator::Schedule(MilliSeconds(caf::pushDataLeadTimeMs), &Forwarder::DeferredPushData, this,
                        data.shared_from_this(), v2xFace->shared_from_this(), node, ctx);
    return false;
  }

  if (zor.getType() == caf::NEIGHBOR || node == nullptr || ctx == nullptr ||
      (ctx->GetNodeType() != caf::NODE_TYPE_VEHICLE && ctx->GetNodeType() != caf::NODE_TYPE_RSU) ||
      ingress.face.getScope() != ::ndn::nfd::FACE_SCOPE_NON_LOCAL ||
      ctx->GetContextFor(ingress.face.getId()) != caf::Context::V2X_FACE ||
      ctx->GetNodeStatus() != caf::NODE_STATUS_ACTIVE) {
    return false;
  }

  const auto nowNs = static_cast<uint64_t>(Simulator::Now().GetNanoSeconds());
  if (creationNs > nowNs ||
      nowNs - creationNs >= uint64_t(caf::pushDataMaxAgeMs) * 1000000ULL) {
    return false;
  }

  auto hopCountTag = data.getTag<lp::HopCountTag>();
  if (hopCountTag != nullptr && *hopCountTag > caf::pushDataMaxHopCount) {
    return false;
  }

  Interest exactInterest(name);
  exactInterest.setCanBePrefix(false);
  auto pitEntry = m_pit.find(exactInterest);
  if (pitEntry == nullptr || pitEntry->getName() != name || pitEntry->isSatisfied ||
      pitEntry->hasInRecords()) {
    return false;
  }
  auto outRecord = pitEntry->getOutRecord(ingress.face);
  if (outRecord == pitEntry->out_end() ||
      outRecord->getExpiry() <= time::steady_clock::now()) {
    return false;
  }

  const auto nodePos = getNodePosition(node);
  if (ctx->GetNodeType() == caf::NODE_TYPE_VEHICLE && !isFinitePoint(nodePos)) {
    return false;
  }
  auto* alertStore = ctx->GetAlertStore();
  if (alertStore->IsDuplicate(name)) {
    auto* registry = ctx->GetDeferredRegistry();
    if (registry->IsRegistered(name)) {
      registry->Cancel(name);
    }
    else {
      ctx->EmitAlertDuplicate(node->GetId(), name);
    }
    return false;
  }
  alertStore->InsertOrUpdate({name, caf::NODE_TYPE_NONE, nodePos});

  pitEntry->deleteOutRecord(ingress.face);
  pitEntry->isSatisfied = true;

  const bool inside = ctx->GetNodeType() == caf::NODE_TYPE_VEHICLE && zor.contains(nodePos);
  auto senderPosTag = data.getTag<lp::SenderPositionTag>();
  auto senderPos = nodePos;
  if (senderPosTag != nullptr) {
    senderPos = convertToPoint(senderPosTag->getPos());
  }

  bool shouldRelay = false;
  if (ctx->GetNodeType() == caf::NODE_TYPE_VEHICLE) {
    if (inside) {
      shouldRelay = true;
    }
    else if (senderPosTag != nullptr && isFinitePoint(senderPos) && !zor.contains(senderPos)) {
      shouldRelay = zor.distanceToBoundary(nodePos) < zor.distanceToBoundary(senderPos);
    }
  }

  if (shouldRelay) {
    const auto v2xId = ctx->GetFaceIdFor(caf::Context::V2X_FACE);
    Face* v2xFace = v2xId == 0 ? nullptr : m_faceTable.get(v2xId);
    if (v2xFace != nullptr) {
      const double dist = nodePos.distanceFromPoint(senderPos);
      const double normalized = std::clamp(1.0 - dist / ctx->GetTxRadius(), 0.0, 1.0);
      const double delayMs = caf::pushRelayBaseDelayMs +
                             caf::pushRelayDistanceDelayMs * normalized;
      const auto event = Simulator::Schedule(MilliSeconds(delayMs),
                                             &Forwarder::DeferredPushData, this,
                                             data.shared_from_this(),
                                             v2xFace->shared_from_this(), node, ctx);
      ctx->GetDeferredRegistry()->Register(name, event);
    }
  }

  if (!inside) {
    m_cs.insert(data);
    this->setExpiryTimer(pitEntry, time::milliseconds(0));
  }
  return inside;
}

void
Forwarder::OnOutgoingAlert(const Data& data, Face& egress, ns3::Ptr<ns3::Node> node, ns3::Ptr<ns3::caf::Context> ctx)
{
  using namespace ns3;
  NFD_LOG_DEBUG("out=" << egress.getId() << " alert=" << data.getName());

  if (ctx->GetNodeStatus() != caf::NODE_STATUS_ACTIVE) {
    NFD_LOG_DEBUG("out=" << egress.getId() << " alert=" << data.getName() << " decision=drop since node is inactive");
    return;
  }

  ctx->EmitAlertOutgoing(node->GetId(), data.getName(), egress.getId(), ctx->GetNodeType());

  SetSenderTags(data, node, ctx);
  
  this->onOutgoingData(data, egress);
}

void
Forwarder::FloodAlert(const Data& data, ns3::Ptr<ns3::Node> node, ns3::Ptr<ns3::caf::Context> ctx)
{
  data.removeTag<lp::DestinationNodesTag>();
  NFD_LOG_DEBUG("alert=" << data.getName() << " decision=flood");

  for (auto& face : m_faceTable) {
    if (face.getScope() == ::ndn::nfd::FACE_SCOPE_LOCAL) {
      continue;
    }
    this->OnOutgoingAlert(data, face, node, ctx);
  }
}

void
Forwarder::DeferredOutgoingAlert(shared_ptr<const Data> data, shared_ptr<Face> egress, ns3::Ptr<ns3::Node> node, ns3::Ptr<ns3::caf::Context> ctx)
{
  // mark schedule tranmission as completed
  auto registry = ctx->GetDeferredRegistry();
  registry->Complete(data->getName());

  this->OnOutgoingAlert(*data, *egress, node, ctx);
}

bool
Forwarder::AlertVehicleHandler(const Data& data, const FaceEndpoint& ingress, 
                               const ns3::caf::ZoR& zor, ns3::Ptr<ns3::Node> node, ns3::Ptr<ns3::caf::Context> ctx)
{
  using namespace ns3;

  // extract name and alert store
  const Name& name = data.getName();
  auto as = ctx->GetAlertStore();
  const bool flooding = caf::GetForwardingMode() == caf::FORWARDING_BROADCAST;

  // extract node position
  auto mobility = node->GetObject<MobilityModel>();
  if (mobility == nullptr) {
    NFD_LOG_DEBUG("in=" << ingress << " alert=" << data.getName() << " decision=drop since mobility is nullptr");
    return false;
  }
  auto nodePos = convertToPoint(mobility->GetPosition());
  
  // extract sender type
  auto senderTypeTag = data.getTag<lp::SenderTypeTag>();
  caf::NodeType senderType = senderTypeTag != nullptr ? static_cast<caf::NodeType>(senderTypeTag->get()) : caf::NODE_TYPE_NONE;

  // extract sender position
  auto senderPosTag = data.getTag<lp::SenderPositionTag>();
  if (senderPosTag == nullptr) {
    // if NON_LOCAL face received packet without sender position then ignore it
    if (ingress.face.getScope() != ::ndn::nfd::FACE_SCOPE_LOCAL) {
      NFD_LOG_DEBUG("in=" << ingress << " alert=" << data.getName() << " decision=drop since sender position is unavailable");
      return false;
    }

    // insert before egress selection because FloodAlert transmits synchronously
    as->InsertOrUpdate({name, caf::NODE_TYPE_VEHICLE, nodePos});

    // otherwise it's the producer of the alert message, send immediately
    if (flooding) {
      this->FloodAlert(data, node, ctx);
    } else if (ctx->IsRsuAvailable()) {
      NFD_LOG_DEBUG("in=" << ingress << " alert=" << data.getName() << " decision=forward to Rsu");

      auto v2i = ctx->GetFaceIdFor(ctx->V2I_FACE);
      if (v2i != 0) {
        auto& face = *m_faceTable.get(v2i);
        this->OnOutgoingAlert(data, face, node, ctx);
      }
    } else {
      NFD_LOG_DEBUG("in=" << ingress << " alert=" << data.getName() << " decision=forward to vehicles");

      auto v2v = ctx->GetFaceIdFor(ctx->V2V_FACE);
      if (v2v != 0) {
        auto& face = *m_faceTable.get(v2v);
        this->OnOutgoingAlert(data, face, node, ctx);
      }
    }

    return zor.contains(nodePos);
  }
  auto senderPos = convertToPoint(senderPosTag->getPos());
  
  // is duplicate?
  if (as->IsDuplicate(name)) {
    auto registry = ctx->GetDeferredRegistry();

    // check whether pending transmission
    if (registry->IsRegistered(name)) {

      // if vehicle outside and sender is closer than the node in references to ZoR
      // then cancel
      if (!zor.contains(nodePos)) {
        if (zor.contains(senderPos) || zor.distanceToBoundary(senderPos) < zor.distanceToBoundary(nodePos)) {
          NFD_LOG_DEBUG("in= " << ingress << " alert=" << data.getName() << " timer cancelled because sender closer to ZoR");
          registry->Cancel(name);
        }
      } 

      // if vehicle inside and node is closer than the sender in references to original sender
      // then cancel
      else {
        auto entry = as->Get(name);
        if (entry != nullptr && entry->senderPos.distanceFromPoint(nodePos) < entry->senderPos.distanceFromPoint(senderPos)) {
          NFD_LOG_DEBUG("in= " << ingress << " alert=" << data.getName() << " timer cancelled because sender farther then node");
          registry->Cancel(name);
        }
      }

    } else {
      NFD_LOG_DEBUG("in=" << ingress << " alert=" << data.getName() << " decision=drop because duplicate alert");
      ctx->EmitAlertDuplicate(node->GetId(), name);
    }
    return false;
  } else {
    as->InsertOrUpdate({name, senderType, senderPos});
  }

  if (flooding) {
    this->FloodAlert(data, node, ctx);
    return zor.contains(nodePos);
  }
  
  // geocast check: prevent alert from moving away from the ZoR
  if (!zor.contains(nodePos)) {
    if (zor.contains(senderPos) || zor.distanceToBoundary(senderPos) < zor.distanceToBoundary(nodePos)) {
      NFD_LOG_DEBUG("in=" << ingress << " alert=" << data.getName() << " decision=drop since sender is closer");
      return false;
    }
  }

  // compute tMax
  auto tTx = (data.wireEncode().size() * 8) / ctx->GetTxRate(); // transmission delay
  auto tProp = ctx->GetTxRadius() / (3 * 1e8);                  // propagation delay
  auto tBuffer = 0.002;                                         // lower-layer headers + CSMA/CA backoff + queueing (empirical)
  auto tMax_in_ms = (tTx + tProp + tBuffer) * 1e3;

  // compute deferred delay
  auto dist = nodePos.distanceFromPoint(senderPos);
  auto delay_in_ms = 2 * tMax_in_ms * std::clamp((1 - dist / ctx->GetTxRadius()), 0.0, 1.0); // 2 * ( .. ) because RTT

  // if not from a RSU, check whether RSU is available?
  auto ingressCtx = ctx->GetContextFor(ingress.face.getId());
  nfd::face::Face *face = nullptr;

  if (ingressCtx != ctx->V2I_FACE && senderType != caf::NODE_TYPE_RSU && ctx->IsRsuAvailable()) {
    NFD_LOG_DEBUG("in=" << ingress << " alert=" << data.getName() << " decision=forward to Rsu deferred until "<<delay_in_ms<<"ms");

    auto v2i = ctx->GetFaceIdFor(ctx->V2I_FACE);
    if (v2i != 0) {
      face = m_faceTable.get(v2i);
      data.removeTag<lp::DestinationNodesTag>();
    }
  } else {
    NFD_LOG_DEBUG("in=" << ingress << " alert=" << data.getName() << " decision=forward to vehicles deferred until "<<delay_in_ms<<"ms");

    auto v2v = ctx->GetFaceIdFor(ctx->V2V_FACE);
    if (v2v != 0) {
      face = m_faceTable.get(v2v);
    }
  }

  // schedule forwarding
  if (face != nullptr) {
    EventId event = Simulator::Schedule(ns3::NanoSeconds(delay_in_ms * 1e6), 
      &Forwarder::DeferredOutgoingAlert, this, data.shared_from_this(), face->shared_from_this(), node, ctx);
    auto registry = ctx->GetDeferredRegistry();
    registry->Register(name, event);
  }
  
  return zor.contains(nodePos);
}

bool
Forwarder::AlertRsuHandler(const Data& data, const FaceEndpoint& ingress, 
                           const ns3::caf::ZoR& zor, ns3::Ptr<ns3::Node> node, ns3::Ptr<ns3::caf::Context> ctx)
{
  using namespace ns3;
  
  auto& name = data.getName();
  auto as = ctx->GetAlertStore();
  const bool flooding = caf::GetForwardingMode() == caf::FORWARDING_BROADCAST;

  // is duplicate?
  if (as->IsDuplicate(name)) {
    NFD_LOG_DEBUG("in=" << ingress << " alert=" << data.getName() << " decision=drop because duplicate alert");
    ctx->EmitAlertDuplicate(node->GetId(), name);
    return false;
  } else {
    // don't care about sender type and sender position
    as->InsertOrUpdate({name, caf::NODE_TYPE_NONE, {}});
  }

  if (flooding) {
    this->FloodAlert(data, node, ctx);
    return checkInside(node, zor);
  }

  auto dstNodesTag = data.getTag<lp::DestinationNodesTag>();
  if (dstNodesTag == nullptr) {
    dstNodesTag = make_shared<lp::DestinationNodesTag>();
    
    // if network has RSU inside ZoR, return them
    // otherwise return the nearest RSU in the network (it can be the current node)
    dstNodesTag->set(caf::ComputeDestinationNodes(*ctx->GetRoutingInfo(),*ctx->GetPositionInfo(), ctx->GetTxRadius(), node->GetId(), zor));
  }
  
  // if node in dstNodesTag then forward the message to V2I face
  if (dstNodesTag->contains(node->GetId())) {
    NFD_LOG_DEBUG("in=" << ingress << " alert=" << data.getName() << " decision=forward to vehicles");

    auto v2i = ctx->GetFaceIdFor(ctx->V2I_FACE);
    if (v2i != 0) {
      auto& face = *m_faceTable.get(v2i);
      data.removeTag<lp::DestinationNodesTag>();

      this->OnOutgoingAlert(data, face, node, ctx);
      
      // remove current nodeId from destination list
      dstNodesTag->remove(node->GetId());
    }
  }
  
  // compute all outgoing faces for the dstNodes (using MIRA)
  if (!dstNodesTag->get().empty()) {
    auto entries = caf::Mira(*ctx->GetRoutingInfo(), dstNodesTag->get(), node->GetId());
    
    for (auto& entry: entries) {
      dstNodesTag->set(entry.second);
      data.setTag(dstNodesTag);
      
      auto& face = *m_faceTable.get(entry.first);

      this->OnOutgoingAlert(data, face, node, ctx);
    }
  }

  return checkInside(node, zor);
}

}
