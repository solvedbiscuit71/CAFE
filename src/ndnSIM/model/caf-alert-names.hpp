/* -*- Mode:C++; c-file-style:"gnu"; indent-tabs-mode:nil; -*- */
/**
 * Internal names used by the benchmark emergency-alert comparison modes.
 */
#ifndef CAF_ALERT_NAMES_HPP
#define CAF_ALERT_NAMES_HPP

#include <ndn-cxx/name.hpp>

namespace ns3 {
namespace caf {

inline const ndn::Name&
EmergencyAlertPrefix()
{
  static const ndn::Name prefix("/alert/emergency/veh");
  return prefix;
}

inline const ndn::Name&
PushBeaconPrefix()
{
  static const ndn::Name prefix("/alert/push-vndn/beacon");
  return prefix;
}

} // namespace caf
} // namespace ns3

#endif // CAF_ALERT_NAMES_HPP
