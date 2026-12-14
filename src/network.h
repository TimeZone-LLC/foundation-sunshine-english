/**
 * @file src/network.h
 * @brief Declarations for networking related functions.
 */
#pragma once

#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include <boost/asio.hpp>

#include <enet/enet.h>

#include "utility.h"

namespace net {
  void
  free_host(ENetHost *host);

  /**
   * @brief Map a specified port based on the base port.
   * @param port The port to map as a difference from the base port.
   * @return The mapped port number.
   * @examples
   * std::uint16_t mapped_port = net::map_port(1);
   * @examples_end
   * @todo Ensure port is not already in use by another application.
   */
  std::uint16_t
  map_port(int port);

  using host_t = util::safe_ptr<ENetHost, free_host>;
  using peer_t = ENetPeer *;
  using packet_t = util::safe_ptr<ENetPacket, enet_packet_destroy>;

  enum net_e : int {
    PC,  ///< PC
    LAN,  ///< LAN
    WAN  ///< WAN
  };

  enum af_e : int {
    IPV4,  ///< IPv4 only
    BOTH  ///< IPv4 and IPv6
  };

  net_e
  from_enum_string(const std::string_view &view);
  std::string_view
  to_enum_string(net_e net);

  net_e
  from_address(const std::string_view &view);

  host_t
  host_create(af_e af, ENetAddress &addr, std::uint16_t port);

  /**
   * @brief Fill an ENet address from a host string and port.
   *
   * Numeric IPv4 and IPv6 addresses are converted directly, so wildcard addresses such as `::` work even when the
   * host has no non-loopback address of that family. Host names are resolved through ENet.
   *
   * @param addr ENet address to fill.
   * @param host Numeric address or host name.
   * @param port UDP port number.
   * @return `true` if the address was filled, `false` if the host could not be resolved.
   */
  bool
  set_enet_address(ENetAddress &addr, const std::string &host, std::uint16_t port);

  /**
   * @brief Get the address family enum value from a string.
   * @param view The config option value.
   * @return The address family enum value.
   */
  af_e
  af_from_enum_string(const std::string_view &view);

  /**
   * @brief Get the effective address family for listening sockets.
   * @details An IPv4 bind address narrows dual-stack mode to IPv4 so the socket protocol matches the bind endpoint.
   * @param af Configured address family.
   * @return IPv4 for a valid IPv4 bind address in dual-stack mode, or `af` otherwise.
   */
  af_e
  get_effective_address_family(af_e af);

  /**
   * @brief Get the wildcard binding address for a given address family.
   * @param af Address family.
   * @return Normalized address.
   */
  std::string_view
  af_to_any_address_string(af_e af);

  /**
   * @brief Get the binding address to use based on config.
   * @param af Address family.
   * @return The configured bind address or wildcard if not configured.
   */
  std::string get_bind_address(af_e af);

  /**
   * @brief Get the loopback host used to open the local Web UI.
   * @details The configuration HTTPS service keeps an IPv4 loopback listener
   *          for local GUI/tray access even when a concrete interface address
   *          is configured.
   * @return URL-safe host name or address.
   */
  std::string
  get_web_ui_host();

  /**
   * @brief Convert an address to a normalized form.
   * @details Normalization converts IPv4-mapped IPv6 addresses into IPv4 addresses.
   * @param address The address to normalize.
   * @return Normalized address.
   */
  boost::asio::ip::address
  normalize_address(boost::asio::ip::address address);

  /**
   * @brief Compare a socket peer with a stored numeric address, including IPv4-mapped IPv6.
   * @param peer The socket peer address.
   * @param stored_address The numeric address recorded for a session.
   * @return `true` if both name the same address after normalization; unparsable addresses never match.
   */
  bool
  peer_address_matches(const boost::asio::ip::address &peer, std::string_view stored_address);

  /**
   * @brief Get the given address in normalized string form.
   * @details Normalization converts IPv4-mapped IPv6 addresses into IPv4 addresses.
   * @param address The address to normalize.
   * @return Normalized address in string form.
   */
  std::string
  addr_to_normalized_string(boost::asio::ip::address address);

  /**
   * @brief Get the given address in a normalized form for the host portion of a URL.
   * @details Normalization converts IPv4-mapped IPv6 addresses into IPv4 addresses.
   * @param address The address to normalize and escape.
   * @return Normalized address in URL-escaped string.
   */
  std::string
  addr_to_url_escaped_string(boost::asio::ip::address address);

  /**
   * @brief Get the encryption mode for the given remote endpoint address.
   * @param address The address used to look up the desired encryption mode.
   * @return The WAN or LAN encryption mode, based on the provided address.
   */
  int
  encryption_mode_for_address(boost::asio::ip::address address);

  /**
   * @brief Pick the video FEC percentage for a peer address.
   * @details Local and LAN peers use `lan_fec_percentage`, every other peer `fec_percentage`.
   * @param address The peer address.
   * @return The percentage of parity packets to add per frame.
   */
  int
  fec_percentage_for_address(boost::asio::ip::address address);

  /**
   * @brief Whether video sends to a peer are paced within each frame.
   * @details WAN peers are always paced; LAN and local peers follow `lan_video_pacing`.
   * @param address The peer address.
   * @return True when the sender must spread a frame's packets over time.
   */
  bool
  video_pacing_for_address(boost::asio::ip::address address);

  /**
   * @brief Returns a string for use as the instance name for mDNS.
   * @param hostname The hostname to use for instance name generation.
   * @return Hostname-based instance name or "Sunshine" if hostname is invalid.
   */
  std::string
  mdns_instance_name(const std::string_view &hostname);
}  // namespace net
