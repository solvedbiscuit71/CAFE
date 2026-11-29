/* -*- Mode:C++; c-file-style:"gnu"; indent-tabs-mode:nil; -*- */
/**
 * Internal names used by the benchmark emergency-alert comparison modes.
 */
#ifndef CAF_ALERT_NAMES_HPP
#define CAF_ALERT_NAMES_HPP

#include <ndn-cxx/name.hpp>
#include <cstdint>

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

inline constexpr uint8_t pushBeaconHopLimit = 16;
inline constexpr uint32_t pushBeaconLifetimeMs = 100;
inline constexpr uint32_t pushDataLeadTimeMs = 5;
inline constexpr uint32_t pushDataMaxAgeMs = 10000;
inline constexpr uint8_t pushDataMaxHopCount = 16;
inline constexpr double pushRelayBaseDelayMs = 0.25;
inline constexpr double pushRelayDistanceDelayMs = 0.75;

} // namespace caf
} // namespace ns3

#endif // CAF_ALERT_NAMES_HPP
