/**
 * @file src/nvhttp.h
 * @brief Declarations for the nvhttp (GameStream) server.
 */
// macros
#pragma once

// standard includes
#include <chrono>
#include <cstddef>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// lib includes
#include <boost/property_tree/ptree.hpp>
#include <nlohmann/json.hpp>
#include <Simple-Web-Server/server_https.hpp>
// local includes
#include "crypto.h"
#include "thread_safe.h"
#include "version.h"

/**
 * @brief Contains all the functions and variables related to the nvhttp (GameStream) server.
 */
namespace nvhttp {

  /**
   * @brief The protocol version.
   * @details The version of the GameStream protocol we are mocking.
   * @note The negative 4th number indicates to Moonlight that this is Sunshine.
   */
  constexpr auto VERSION = "7.1.431.-1";

  /**
   * @brief The GFE version we are replicating.
   */
  constexpr auto GFE_VERSION = "3.23.0.74";

  /**
   * @brief The Sunshine version we are replicating.
   */
  constexpr auto SUNSHINE_VERSION = PROJECT_NAME " " PROJECT_VER;

  /**
   * @brief The HTTP port, as a difference from the config port.
   */
  constexpr auto PORT_HTTP = 0;

  /**
   * @brief The HTTPS port, as a difference from the config port.
   */
  constexpr auto PORT_HTTPS = -5;

  /** Maximum number of pairing sessions retained at one time. */
  constexpr std::size_t MAX_PENDING_PAIRING_SESSIONS = 32;

  /** Number of hexadecimal characters in a Web UI pairing request identifier. */
  constexpr std::size_t PAIRING_ID_SIZE = 32;

  /** Maximum number of bytes accepted for a paired-client display name. */
  constexpr std::size_t MAX_PAIRING_CLIENT_NAME_SIZE = 128;

  /** Lifetime of an incomplete pairing session. */
  constexpr auto PAIRING_SESSION_TIMEOUT = std::chrono::minutes { 5 };

  /**
   * @brief Start the nvhttp server.
   * @examples
   * nvhttp::start();
   * @examples_end
   */
  void
  start();
  /**
   * @brief Setup the nvhttp server.
   * @param pkey
   * @param cert
   */
  void setup(const std::string &pkey, const std::string &cert);

  class SunshineHTTPS: public SimpleWeb::HTTPS {
  public:
    SunshineHTTPS(boost::asio::io_context &io_context, boost::asio::ssl::context &ctx):
        SimpleWeb::HTTPS(io_context, ctx) {
    }

    virtual ~SunshineHTTPS() {
      // Gracefully shutdown the TLS connection
      SimpleWeb::error_code ec;
      shutdown(ec);
    }
  };

  using req_https_t = std::shared_ptr<typename SimpleWeb::ServerBase<SunshineHTTPS>::Request>;

  /// Return the UUID authenticated by the paired client certificate on this
  /// request's TLS connection. An empty value means no paired identity exists.
  std::string get_client_cert_uuid_from_request(req_https_t request);

  enum class PAIR_PHASE {
    NONE,  ///< Sunshine is not in a pairing phase
    GETSERVERCERT,  ///< Sunshine is in the get server certificate phase
    CLIENTCHALLENGE,  ///< Sunshine is in the client challenge phase
    SERVERCHALLENGERESP,  ///< Sunshine is in the server challenge response phase
    CLIENTPAIRINGSECRET  ///< Sunshine is in the client pairing secret phase
  };

  /**
   * @brief Final result shared between the pairing protocol and a waiting PIN submission.
   */
  struct pairing_completion_t {
    std::condition_variable condition;
    std::mutex mutex;
    std::optional<bool> result;
  };

  struct pair_session_t {
    struct {
      std::string uniqueID = {};
      std::string cert = {};
      std::string name = {};
    } client;

    std::unique_ptr<crypto::aes_t> cipher_key = {};
    std::vector<uint8_t> clienthash = {};

    std::string serversecret = {};
    std::string serverchallenge = {};
    std::shared_ptr<pairing_completion_t> completion = std::make_shared<pairing_completion_t>();

    struct {
      util::Either<
        std::shared_ptr<typename SimpleWeb::ServerBase<SimpleWeb::HTTP>::Response>,
        std::shared_ptr<typename SimpleWeb::ServerBase<SunshineHTTPS>::Response>>
        response;
      std::string salt = {};
      std::string id = {};
      std::string device_name = {};
      std::string address = {};
      std::chrono::steady_clock::time_point expires_at = std::chrono::steady_clock::time_point::max();
      bool awaiting_approval = false;
    } async_insert_pin;

    /**
     * @brief used as a security measure to prevent out of order calls
     */
    PAIR_PHASE last_phase = PAIR_PHASE::NONE;
    bool failed = false;
  };

  /** Operator-visible context for a pairing request awaiting PIN approval. */
  struct pending_pairing_t {
    std::string id;
    std::string name;
    std::string address;
  };

  /** Result of inserting a pairing session into the bounded registry. */
  enum class pair_session_insert_e {
    ADDED,
    ALREADY_EXISTS,
    FULL,
    ENTROPY_FAILURE
  };

  bool
  is_valid_pairing_id(std::string_view pairing_id);

  bool
  is_valid_pairing_pin(std::string_view pin);

  bool
  is_valid_pairing_name(std::string_view name);

  pair_session_insert_e
  insert_pair_session(pair_session_t sess, std::string &pairing_id);

  /**
   * @brief Evict an abandoned in-progress pairing session for a client.
   *
   * A fresh `getservercert` means the client abandoned its previous handshake: the phase
   * machine never accepts `getservercert` twice for one session, so the old handshake cannot
   * resume. Sessions still waiting for PIN approval (`last_phase == NONE`) are left untouched,
   * so a stray `getservercert` cannot displace a pending approval. The evicted session is
   * completed as failed, waking any PIN submitter waiting on it.
   *
   * @param unique_id Client-provided pairing-session identifier.
   * @return `true` when an in-progress session was evicted.
   */
  bool
  evict_abandoned_pair_session(const std::string &unique_id);

  void
  expire_pair_sessions(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());

  std::vector<pending_pairing_t>
  get_pending_pairings();

  bool
  cancel_pairing(std::string_view pairing_id);

  /**
   * @brief removes the temporary pairing session
   * @param sess
   */
  void remove_session(pair_session_t &sess);

  /**
   * @brief Pair, phase 1
   *
   * Moonlight will send a salt and client certificate, we'll also need the user provided pin.
   *
   * PIN and SALT will be used to derive a shared AES key that needs to be stored
   * in order to be used to decrypt_symmetric in the next phases.
   *
   * At this stage we only have to send back our public certificate.
   */
  void getservercert(pair_session_t &sess, boost::property_tree::ptree &tree, const std::string &pin, const std::string &client_name);

  /**
   * @brief Pair, phase 2
   *
   * Using the AES key that we generated in phase 1 we have to decrypt the client challenge,
   *
   * We generate a SHA256 hash with the following:
   *  - Decrypted challenge
   *  - Server certificate signature
   *  - Server secret: a randomly generated secret
   *
   * The hash + server_challenge will then be AES encrypted and sent as the `challengeresponse` in the returned XML
   */
  void clientchallenge(pair_session_t &sess, boost::property_tree::ptree &tree, const std::string &challenge);

  /**
   * @brief Pair, phase 3
   *
   * Moonlight will send back a `serverchallengeresp`: an AES encrypted client hash,
   * we have to send back the `pairingsecret`:
   * using our private key we have to sign the certificate_signature + server_secret (generated in phase 2)
   */
  void serverchallengeresp(pair_session_t &sess, boost::property_tree::ptree &tree, const std::string &encrypted_response);

  /**
   * @brief Pair, phase 4 (final)
   *
   * We now have to use everything we exchanged before in order to verify and finally pair the clients
   *
   * We'll check the client_hash obtained at phase 3, it should contain the following:
   *   - The original server_challenge
   *   - The signature of the X509 client_cert
   *   - The unencrypted client_pairing_secret
   * We'll check that SHA256(server_challenge + client_public_cert_signature + client_secret) == client_hash
   *
   * Then using the client certificate public key we should be able to verify that
   * the client secret has been signed by Moonlight
   */
  void clientpairingsecret(pair_session_t &sess, std::shared_ptr<safe::queue_t<crypto::x509_t>> &add_cert, boost::property_tree::ptree &tree, const std::string &client_pairing_secret);

  /**
   * @brief Apply the user supplied PIN to an explicitly selected pairing request.
   * @param pairing_id Unguessable identifier of the pairing request to approve.
   * @param pin The user supplied pin.
   * @param name The user supplied name.
   * @return `true` if Moonlight proves the PIN by completing the handshake, `false` otherwise.
   * @note The handshake wait uses the configured `ping_timeout`.
   * @examples
   * bool pin_status = nvhttp::pin("0123456789abcdef0123456789abcdef", "1234", "laptop");
   * @examples_end
   */
  bool
  pin(std::string_view pairing_id, std::string pin, std::string name);

  /**
   * @brief Remove single client.
   * @examples
   * nvhttp::unpair_client("4D7BB2DD-5704-A405-B41C-891A022932E1");
   * @examples_end
   * @return 1 when the client was removed (with an unreadable state file the file is rebuilt,
   *         and 1 does not guarantee that rewrite succeeded), 0 when no client matched, and -1
   *         when the state file is readable but could not be saved (the client stays paired).
   */
  int
  unpair_client(std::string uniqueid);

  /**
   * @brief Rename a paired client.
   * @param uuid The unique ID of the client to rename.
   * @param new_name The new display name for the client.
   * @return True if the client was found and renamed.
   */
  bool
  rename_client(const std::string &uuid, const std::string &new_name);

  /**
   * @brief Get all paired clients.
   * @return The list of all paired clients.
   * @examples
   * nlohmann::json clients = nvhttp::get_all_clients();
   * @examples_end
   */
  nlohmann::json get_all_clients();;

  std::string
  get_pair_name();

  /**
   * @brief Set a preset PIN for QR code pairing.
   * @param pin The PIN to preset (4 digits).
   * @param name The client name to use for pairing.
   * @param timeout_seconds How long the preset PIN is valid (default 120s).
   * @return True if the preset PIN was set successfully.
   */
  bool
  set_preset_pin(const std::string &pin, const std::string &name, int timeout_seconds = 120);

  /**
   * @brief Atomically get and clear the preset PIN if it's still valid.
   * @return The preset PIN string, or empty string if expired/not set.
   */
  std::string
  consume_preset_pin();

  /**
   * @brief Clear any preset PIN (for cancel action).
   */
  void
  clear_preset_pin();

  /**
   * @brief Get the current QR pair status.
   * @return "active", "paired", "expired", or "inactive".
   */
  std::string
  get_qr_pair_status();

  /**
   * @brief Remove all paired clients.
   * @examples
   * nvhttp::erase_all_clients();
   * @examples_end
   */
  void
  erase_all_clients();
}  // namespace nvhttp
