/*
C++ HTTP/2 - DIAMETER Gateway Service (translation agent)
https://github.com/testillano/h2diagent
Licensed under the MIT License. Copyright (c) 2024 Eduardo Ramos
*/

#include <nghttp2/asio_http2_client.h>
#include <nghttp2/asio_http2_server.h>

#include <algorithm>
#include <atomic>
#include <boost/asio/post.hpp>
#include <cctype>
#include <chrono>
#include <ert/diametercodec/codec/Avp.hpp>
#include <ert/diametercodec/codec/Message.hpp>
#include <ert/h2diagent/Admin.hpp>
#include <ert/h2diagent/CapabilitiesAvps.hpp>
#include <ert/h2diagent/CommandNames.hpp>
#include <ert/h2diagent/DecodeAs.hpp>
#include <ert/h2diagent/Gateway.hpp>
#include <ert/tracing/Logger.hpp>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <stdexcept>

namespace ert {
namespace h2diagent {

namespace {

// Sanitize an AVP name into a valid Prometheus label key (e.g.
// "CC-Request-Type" -> "cc_request_type"): lowercase alphanumerics, any other
// character becomes '_', and a leading digit is prefixed with '_'.
std::string sanitizeLabelKey(const std::string& name) {
    std::string out;
    out.reserve(name.size());
    for (unsigned char c : name) {
        out += std::isalnum(c) ? static_cast<char>(std::tolower(c)) : '_';
    }
    if (out.empty() || std::isdigit(static_cast<unsigned char>(out[0]))) out.insert(out.begin(), '_');
    return out;
}

// nghttp2-asio API portability: some versions expose response::io_service(),
// newer ones response::io_context() (identical type since Boost 1.66, where
// io_service is a typedef of io_context). Select whichever exists at compile
// time so h2diagent builds against either flavor (github upstream vs fork).
template <typename R>
auto responseIoContext(const R& r, int) -> decltype(r.io_context()) {
    return r.io_context();
}
template <typename R>
auto responseIoContext(const R& r, long) -> decltype(r.io_service()) {
    return r.io_service();
}

// Application-ID to interface name mapping
std::string appIdToInterface(uint32_t appId) {
    switch (appId) {
        case 16777238:
            return "gx";
        case 16777236:
            return "rx";
        case 16777302:
            return "sy";
        case 4:
            return "cc";  // Credit-Control (base)
        default:
            return "app-" + std::to_string(appId);
    }
}

// Command-code to abbreviation (request form)
std::string commandCodeToName(uint32_t code) {
    switch (code) {
        case 257:
            return "CER";
        case 258:
            return "RAR";
        case 265:
            return "AAR";
        case 271:
            return "ACR";
        case 272:
            return "CCR";
        case 274:
            return "ASR";
        case 275:
            return "STR";
        case 280:
            return "DWR";
        case 282:
            return "DPR";
        case 300:
            return "SNR";  // Sy Spending-Limit
        default:
            return "CMD-" + std::to_string(code);
    }
}

// Extract command code from Diameter binary header
uint32_t extractCommandCode(const std::vector<uint8_t>& msg) {
    if (msg.size() < 20) return 0;
    return (uint32_t(msg[5]) << 16) | (uint32_t(msg[6]) << 8) | uint32_t(msg[7]);
}

// Extract application-id from Diameter binary header
uint32_t extractApplicationId(const std::vector<uint8_t>& msg) {
    if (msg.size() < 20) return 0;
    return (uint32_t(msg[8]) << 24) | (uint32_t(msg[9]) << 16) | (uint32_t(msg[10]) << 8) | uint32_t(msg[11]);
}

// Extract hop-by-hop from Diameter binary header
uint32_t extractHopByHop(const std::vector<uint8_t>& msg) {
    if (msg.size() < 20) return 0;
    return (uint32_t(msg[12]) << 24) | (uint32_t(msg[13]) << 16) | (uint32_t(msg[14]) << 8) | uint32_t(msg[15]);
}

// Extract end-to-end from Diameter binary header
uint32_t extractEndToEnd(const std::vector<uint8_t>& msg) {
    if (msg.size() < 20) return 0;
    return (uint32_t(msg[16]) << 24) | (uint32_t(msg[17]) << 16) | (uint32_t(msg[18]) << 8) | uint32_t(msg[19]);
}

// Check if request (R-bit set)
bool isRequest(const std::vector<uint8_t>& msg) {
    if (msg.size() < 20) return false;
    return (msg[4] & 0x80) != 0;
}

}  // anonymous namespace

// ============================================================================
// getDictionary - select dictionary by Application-Id
// ============================================================================
const diametercodec::stack::Dictionary& Gateway::getDictionary(uint32_t appId) const {
    auto it = dictionaries_.find(appId);
    if (it != dictionaries_.end()) return it->second;
    // Fallback: try appId 0 (base protocol / single-dict mode)
    auto base = dictionaries_.find(0);
    if (base != dictionaries_.end()) return base->second;
    // Last resort: return first available or default empty
    if (!dictionaries_.empty()) return dictionaries_.begin()->second;
    return defaultDictionary_;
}

// ============================================================================
// Constructor / Destructor
// ============================================================================

Gateway::Gateway(boost::asio::io_context& io, const GatewayConfig& config) : io_(io), config_(config) {}

Gateway::~Gateway() { stop(); }

// ============================================================================
// start
// ============================================================================
void Gateway::start() {
    LOGWARNING(ert::tracing::Logger::warning("Starting h2diagent gateway", ERT_FILE_LOCATION));

    // Load dictionaries (multi-stack: each file has its own application-id)
    for (const auto& dictPath : config_.dictionaryPaths) {
        std::ifstream ifs(dictPath);
        if (ifs.is_open()) {
            nlohmann::json dictJson = nlohmann::json::parse(ifs);

            // Extract application-id from the dictionary JSON
            uint32_t appId = 0;
            auto appIdIt = dictJson.find("application-id");
            if (appIdIt != dictJson.end()) {
                appId = appIdIt->get<uint32_t>();
            }

            // Load directly into map (Dictionary has internal Avp pointers
            // to itself, so it cannot be moved after load)
            dictionaries_[appId].load(dictJson);
            loadedDictionaries_.emplace_back(dictPath, appId);
            for (const auto& conflict : helpers::collectCommandNames(dictJson, commandNames_)) {
                LOGWARNING(
                    ert::tracing::Logger::warning(ert::tracing::Logger::asString("Command name conflict in %s: %s",
                                                                                 dictPath.c_str(), conflict.c_str()),
                                                  ERT_FILE_LOCATION));
            }

            LOGWARNING(ert::tracing::Logger::warning(
                ert::tracing::Logger::asString("Dictionary loaded: %s (application-id: %u)", dictPath.c_str(), appId),
                ERT_FILE_LOCATION));
        } else {
            LOGWARNING(ert::tracing::Logger::warning(
                ert::tracing::Logger::asString("Failed to open dictionary: %s", dictPath.c_str()), ERT_FILE_LOCATION));
        }
    }

    if (dictionaries_.empty()) {
        LOGWARNING(
            ert::tracing::Logger::warning("No dictionaries loaded - codec operations will fail", ERT_FILE_LOCATION));
    }

    // --decode-as: AVP names -> ids, once (fail fast before any service starts)
    std::string decodeAsErr;
    if (!helpers::resolveDecodeAs(config_.decodeAs, dictionaries_, decodeOptions_, decodeAsErr))
        throw std::runtime_error("Invalid --decode-as: " + decodeAsErr);
    for (const auto& [name, form] : config_.decodeAs) {
        LOGWARNING(ert::tracing::Logger::warning(
            ert::tracing::Logger::asString("Decoding OctetString AVP '%s' as '%s'", name.c_str(), form.c_str()),
            ERT_FILE_LOCATION));
    }

    // --- Prometheus metrics ---
    if (config_.metricsEnabled) {
        metrics_ = new ert::metrics::Metrics;
        std::string bindAddressPort = "0.0.0.0:" + std::to_string(config_.prometheusPort);
        if (!metrics_->serve(bindAddressPort)) {
            LOGWARNING(ert::tracing::Logger::warning(
                ert::tracing::Logger::asString("Failed to start prometheus on %s", bindAddressPort.c_str()),
                ERT_FILE_LOCATION));
            delete metrics_;
            metrics_ = nullptr;
        } else {
            LOGWARNING(ert::tracing::Logger::warning(
                ert::tracing::Logger::asString("Prometheus metrics on %s", bindAddressPort.c_str()),
                ERT_FILE_LOCATION));
            // Process resources (CPU, memory, fds, threads) for the dashboard 'Process Resources' row
            metrics_->enableProcessMetrics(config_.productName);
            // HTTP/2 metrics (Gateway-level instrumentation)
            ert::metrics::labels_t familyLabels = {};
            diameter_answers_sent_counter_family_ptr_ =
                &(metrics_->addCounterFamily("h2diagent_diameter_server_answers_sent_counter",
                                             "Diameter answers sent back to peer (Gateway-level)", familyLabels));
            h2_server_requests_received_counter_family_ptr_ = &(metrics_->addCounterFamily(
                "h2diagent_http2_server_requests_received_counter", "HTTP/2 server requests received", familyLabels));
            h2_server_responses_sent_counter_family_ptr_ = &(metrics_->addCounterFamily(
                "h2diagent_http2_server_responses_sent_counter", "HTTP/2 server responses sent", familyLabels));
            h2_client_requests_sent_counter_family_ptr_ =
                &(metrics_->addCounterFamily("h2diagent_http2_client_requests_sent_counter",
                                             "HTTP/2 client requests sent to h2agent", familyLabels));
            h2_client_responses_received_counter_family_ptr_ =
                &(metrics_->addCounterFamily("h2diagent_http2_client_responses_received_counter",
                                             "HTTP/2 client responses received from h2agent", familyLabels));
            sctp_path_state_gauge_family_ptr_ = &(metrics_->addGaugeFamily(
                "h2diagent_diameter_sctp_path_state",
                "SCTP path state per connection and peer address (0 inactive, 1 active, 2 unconfirmed, "
                "3 potentially failed)",
                familyLabels));
            client_connection_state_gauge_family_ptr_ = &(metrics_->addGaugeFamily(
                "h2diagent_diameter_client_connection_state",
                "Diameter client connection state per pooled connection (0 closed, 1 open, 2 reconnecting, "
                "3 capabilities exchange, 4 closing)",
                familyLabels));
            publishCommandNames();
        }
    }

    // --- Diameter Server (inbound from Client) ---
    diametercomm::Peer::Config peerConfig;
    peerConfig.originHost = config_.originHost;
    peerConfig.originRealm = config_.originRealm;
    peerConfig.productName = config_.productName;
    peerConfig.watchdogIntervalSec = config_.watchdogIntervalSec;
    peerConfig.watchdogMaxUnanswered = config_.watchdogMaxUnanswered;
    // Advertise all loaded application-ids in CER/CEA
    for (const auto& [appId, dict] : dictionaries_) {
        if (appId != 0) peerConfig.applicationIds.push_back(appId);
    }

    // SCTP association options (multihoming paths supervision)
    peerConfig.sctp = config_.sctp;

    // --cea-result-code: the CEA outcome (server leg), also set by PUT configuration
    peerConfig.ceaResultCode = config_.ceaResultCode;

    // --cer / --cea: extra capabilities AVPs (fail fast before any service starts)
    const helpers::CapabilitiesBuilt built{config_.originHost, config_.originRealm, config_.productName,
                                           peerConfig.vendorId};
    const auto extraAvps = [&](const nlohmann::json& extra, const std::string& option, const std::string& file,
                               std::vector<uint8_t>& out) {
        if (extra.is_null()) return;
        if (dictionaries_.empty())
            throw std::runtime_error("Invalid " + option + ": no dictionary loaded to encode it");
        std::vector<std::string> dropped;
        std::string err;
        if (!helpers::encodeCapabilitiesAvps(extra, dictionaries_.begin()->second, built, out, dropped, err))
            throw std::runtime_error("Invalid " + option + " '" + file + "': " + err);
        for (const auto& name : dropped) {
            LOGWARNING(ert::tracing::Logger::warning(
                ert::tracing::Logger::asString("%s: AVP '%s' equal to the built one, ignored", option.c_str(),
                                               name.c_str()),
                ERT_FILE_LOCATION));
        }
        LOGWARNING(
            ert::tracing::Logger::warning(ert::tracing::Logger::asString("%s: %zu bytes of extra AVPs from '%s'",
                                                                         option.c_str(), out.size(), file.c_str()),
                                          ERT_FILE_LOCATION));
    };
    extraAvps(config_.cerAvps, "--cer", config_.cerFile, peerConfig.extraCerAvps);
    extraAvps(config_.ceaAvps, "--cea", config_.ceaFile, peerConfig.extraCeaAvps);

    if (config_.diameterPort > 0) {
        // TLS/TCP for the inbound Diameter server: enabled when key+crt provided
        // (mirrors h2agent). Server-auth, plus client verification (mTLS) when a
        // CA is given. Ignored for SCTP transport.
        diametercomm::TlsConfig serverTls;
        serverTls.enabled = (!config_.diameterServerKeyFile.empty() && !config_.diameterServerCrtFile.empty());
        serverTls.certFile = config_.diameterServerCrtFile;
        serverTls.keyFile = config_.diameterServerKeyFile;
        serverTls.keyPassword = config_.diameterServerKeyPassword;
        serverTls.caFile = config_.diameterServerCaFile;
        serverTls.verifyPeer = !config_.diameterServerCaFile.empty();
        peerConfig.tls = serverTls;

        diameterServer_ =
            std::make_unique<diametercomm::DiameterServer>(io_, peerConfig, config_.diameterServerTransport);
        diameterServer_->enableMetrics(metrics_, config_.productName);
        diameterServer_->setRequestCallback(
            [this](std::shared_ptr<diametercomm::Peer> peer, diametercomm::Peer::Buffer&& msg) {
                onDiameterRequest(std::move(peer), std::move(msg));
            });
        // Cross-leg correlation: the stack sees ONE peer (same Origin-Host) with
        // two connections and may return an answer to a client-leg request on
        // the connection it opened to our server leg. Resolve it on the client
        // pool (hop-by-hop, then end-to-end) before dropping it. The pool is
        // created later in start(), before the io_context runs.
        diameterServer_->setUnmatchedAnswerCallback(
            [this](std::shared_ptr<diametercomm::Peer>, const diametercomm::Peer::Buffer& answer) {
                return diameterClientPool_ && diameterClientPool_->tryResolve(answer);
            });
        diameterServer_->listen(config_.diameterServerLocalHost, config_.diameterPort);

        const bool serverTlsOnTcp =
            serverTls.enabled && config_.diameterServerTransport == diametercomm::Transport::TCP;
        LOGWARNING(ert::tracing::Logger::warning(
            ert::tracing::Logger::asString("Diameter server listening on port %d [%s]", config_.diameterPort,
                                           !serverTlsOnTcp ? "plain" : (serverTls.verifyPeer ? "mTLS" : "TLS")),
            ERT_FILE_LOCATION));
    } else {
        LOGWARNING(ert::tracing::Logger::warning("Diameter server disabled (port 0)", ERT_FILE_LOCATION));
    }

    // --- Diameter Client (outbound to Server) ---
    if (!config_.diameterPeerHost.empty()) {
        // TLS/TCP for the outbound Diameter client: enabled by the secure flag
        // (mirrors h2agent client "secure"). Optional CA verifies the server;
        // optional client crt/key enable mTLS. Ignored for SCTP transport.
        diametercomm::TlsConfig clientTls;
        clientTls.enabled = config_.secureDiameterClient;
        clientTls.caFile = config_.diameterClientCaFile;
        clientTls.verifyPeer = !config_.diameterClientCaFile.empty();
        clientTls.certFile = config_.diameterClientCrtFile;
        clientTls.keyFile = config_.diameterClientKeyFile;
        clientTls.keyPassword = config_.diameterClientKeyPassword;
        peerConfig.tls = clientTls;

        // SCTP single-homing: bind the outbound client to a single local source
        // address so its INIT advertises only that address (empty = auto-derive
        // the egress source toward the peer). Prevents advertising non-routable
        // local interfaces (docker0, bridges) that stall the SCTP handshake.
        peerConfig.localAddress = config_.diameterClientLocalHost;

        diameterIo_ = std::make_unique<IoContextPool>(static_cast<std::size_t>(helpers::diameterIoThreads(config_)));
        diameterClientPool_ = std::make_unique<DiameterClientPool>(
            diameterIo_->contexts(), peerConfig, config_.diameterClientTransport,
            static_cast<std::size_t>(config_.diameterConnections < 1 ? 1 : config_.diameterConnections));
        diameterClientPool_->enableMetrics(metrics_, config_.productName);
        // Bidirectional Diameter (RFC 6733): after CER/CEA the remote peer may
        // send server-initiated requests (e.g. RAR/DPR) on a connection WE
        // opened. Forward them to h2agent like any inbound request and answer
        // back on the SAME pooled connection (fromClient=true + originatingClient
        // select the exact client sink for the RAA). Without this the request
        // would be silently dropped.
        diameterClientPool_->setRequestCallback([this](diametercomm::DiameterClient* originating,
                                                       std::shared_ptr<diametercomm::Peer> peer,
                                                       diametercomm::Peer::Buffer&& msg) {
            onDiameterRequest(std::move(peer), std::move(msg), /*fromClient=*/true, originating);
        });
        // Cross-leg correlation, reverse direction: an answer to a server-leg
        // request (e.g. RAA) arriving on a client connection.
        diameterClientPool_->setUnmatchedAnswerCallback([this](const diametercomm::Peer::Buffer& answer) {
            return diameterServer_ && diameterServer_->tryResolve(answer);
        });
        diameterClientPool_->setTimeoutCallback([this](uint32_t hbh) {
            LOGWARNING(ert::tracing::Logger::warning(
                ert::tracing::Logger::asString("Diameter request timed out hbh=0x%08x", hbh), ERT_FILE_LOCATION));
        });
        // Robust reconnection: keep retrying each peer connection with backoff so
        // the gateway recovers if the remote peer restarts or was not yet
        // listening at startup (Kubernetes container/pod ordering is not
        // guaranteed). Each pooled connection reconnects independently, giving
        // graceful degradation (N-1 keep serving while one recovers).
        diameterClientPool_->setReconnectEnabled(true);
        diameterClientPool_->setReconnectBackoff(std::chrono::milliseconds(1000), std::chrono::milliseconds(10000));
        // Queued only: the client threads start at the end of start(), once every
        // component a client callback reaches (h2agent links, server leg) exists.
        diameterClientPool_->connectAll(config_.diameterPeerHost, config_.diameterPeerPort);

        LOGWARNING(ert::tracing::Logger::warning(
            ert::tracing::Logger::asString(
                "Diameter client connecting to %s:%d [%s] (%zu connection%s, %zu thread%s)",
                config_.diameterPeerHost.c_str(), config_.diameterPeerPort,
                (clientTls.enabled && config_.diameterClientTransport == diametercomm::Transport::TCP) ? "TLS"
                                                                                                       : "plain",
                diameterClientPool_->size(), diameterClientPool_->size() == 1 ? "" : "s", diameterIo_->size(),
                diameterIo_->size() == 1 ? "" : "s"),
            ERT_FILE_LOCATION));
    }

    // --- HTTP/2 client towards h2agent (for inbound flow) ---
    // Needed whenever we may RECEIVE Diameter requests to forward to h2agent.
    // That happens on the server leg (diameterPort>0) AND, for bidirectional
    // Diameter, on the client leg too (server-initiated RAR/DPR on the
    // connection we opened, diameterPeerHost set). --h2agent-connections links,
    // each with a dedicated single-threaded io_context (no nghttp2 re-entrancy
    // under load), taken round-robin: one connection would serialize every
    // inbound request on one thread here and one I/O thread in h2agent.
    if (config_.h2agentPort > 0 && (config_.diameterPort > 0 || !config_.diameterPeerHost.empty())) {
        const std::size_t links =
            static_cast<std::size_t>(config_.h2agentConnections < 1 ? 1 : config_.h2agentConnections);
        for (std::size_t i = 0; i < links; ++i) {
            auto link = std::make_unique<H2agentLink>();
            link->index = i;
            link->work = std::make_unique<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>>(
                boost::asio::make_work_guard(link->io));
            link->reconnectTimer = std::make_unique<boost::asio::steady_timer>(link->io);
            link->reconnectBackoff = h2clientReconnectInitial_;
            H2agentLink* l = link.get();
            h2links_.push_back(std::move(link));
            // The session is only ever created/destroyed on the link thread
            // (connectH2Client), so it can be recreated safely on connection loss.
            l->thread = std::thread([l]() { l->io.run(); });
            boost::asio::post(l->io, [this, l]() { connectH2Client(*l); });
        }
    }

    // --- HTTP/2 server for outbound triggers from h2agent ---
    if (config_.http2ServerPort > 0) {
        h2server_ = std::make_unique<nghttp2::asio_http2::server::http2>();
        // nghttp2 serves the whole server on ONE thread by default: every outbound
        // request (json parse, Diameter encode, answer write) would be serialized
        // there, capping the gateway at one core whatever the Diameter workers.
        h2server_->num_threads(static_cast<std::size_t>(helpers::http2ServerThreads(config_)));
        h2server_->handle("/", [this](const nghttp2::asio_http2::server::request& req,
                                      const nghttp2::asio_http2::server::response& res) {
            // Collect request body
            auto body = std::make_shared<std::string>();
            auto method = std::make_shared<std::string>(req.method());
            auto uri = std::make_shared<std::string>(req.uri().path);
            auto headers = std::make_shared<nghttp2::asio_http2::header_map>(req.header());

            // The Diameter answer callback that produces the response runs on the Diameter
            // client IO thread, not on this HTTP/2 server stream's thread. nghttp2 response
            // objects are NOT thread-safe and are only valid while the stream is open, so we
            // must (1) marshal the write back onto the stream's own io_service, and (2) guard
            // against the stream having been closed/destroyed meanwhile (avoids use-after-free
            // and cross-thread nghttp2 access -> SIGSEGV under concurrent load).
            auto closed = std::make_shared<std::atomic<bool>>(false);
            res.on_close([closed](uint32_t) { closed->store(true); });
            // The io_context outlives individual streams; capture it by pointer (valid even
            // after the stream closes) so we can post to it from the foreign thread. Use the
            // portable accessor (io_context() or io_service() depending on nghttp2-asio version).
            auto* serverIo = &responseIoContext(res, 0);

            req.on_data([this, &res, serverIo, body, method, uri, headers, closed](const uint8_t* data,
                                                                                   std::size_t len) {
                if (len > 0) {
                    body->append(reinterpret_cast<const char*>(data), len);
                } else {
                    // End of body - process the request
                    if (metrics_) {
                        auto& counter = h2_server_requests_received_counter_family_ptr_->Add(
                            {{"source", config_.productName}, {"method", *method}});
                        counter.Increment();
                    }
                    onH2agentOutboundRequest(
                        *method, *uri, *body, *headers,
                        [this, &res, serverIo, method, closed](int statusCode, const std::string& responseBody,
                                                               const nghttp2::asio_http2::header_map& extraHeaders) {
                            // This may run on a foreign (Diameter client) thread. Marshal the
                            // response write onto the HTTP/2 server stream's io_service, where
                            // on_close is also serialized, then re-check the closed flag.
                            boost::asio::post(*serverIo, [this, &res, method, closed, statusCode, responseBody,
                                                          extraHeaders]() {
                                if (closed->load()) {
                                    return;  // stream already closed: do not touch res
                                }
                                if (metrics_) {
                                    auto& counter = h2_server_responses_sent_counter_family_ptr_->Add(
                                        {{"source", config_.productName},
                                         {"method", *method},
                                         {"status_code", std::to_string(statusCode)}});
                                    counter.Increment();
                                }
                                nghttp2::asio_http2::header_map h;
                                h.emplace("content-type", nghttp2::asio_http2::header_value{"application/json", false});
                                for (const auto& kv : extraHeaders) h.emplace(kv.first, kv.second);
                                res.write_head(statusCode, h);
                                res.end(responseBody);
                            });
                        });
                }
            });
        });

        boost::system::error_code h2ec;
        h2server_->listen_and_serve(h2ec, "0.0.0.0", std::to_string(config_.http2ServerPort), true);
        if (h2ec) {
            LOGWARNING(ert::tracing::Logger::warning(
                ert::tracing::Logger::asString("HTTP/2 server failed to start on port %d: %s", config_.http2ServerPort,
                                               h2ec.message().c_str()),
                ERT_FILE_LOCATION));
        } else {
            LOGWARNING(ert::tracing::Logger::warning(
                ert::tracing::Logger::asString("HTTP/2 server listening on port %d (%d threads)",
                                               config_.http2ServerPort, helpers::http2ServerThreads(config_)),
                ERT_FILE_LOCATION));
        }
    } else {
        LOGWARNING(ert::tracing::Logger::warning("HTTP/2 server disabled (port 0)", ERT_FILE_LOCATION));
    }

    // --- Admin interface (/admin/v1) ---
    if (config_.adminPort > 0) {
        startAdminServer();
    } else {
        LOGWARNING(ert::tracing::Logger::warning("Admin server disabled (port 0)", ERT_FILE_LOCATION));
    }

    // --- Connection and SCTP path state gauges (refreshed every second) ---
    if (metrics_ && client_connection_state_gauge_family_ptr_ &&
        (diameterClientPool_ ||
         (diameterServer_ && config_.diameterServerTransport == diametercomm::Transport::SCTP))) {
        gaugesTimer_ = std::make_unique<boost::asio::steady_timer>(io_);
        refreshConnectionGauges();
        scheduleConnectionGauges();
    }

    // Diameter client threads last: their callbacks use every component above.
    if (diameterIo_) diameterIo_->start();

    LOGWARNING(ert::tracing::Logger::warning("h2diagent gateway started", ERT_FILE_LOCATION));
}

// ============================================================================
// Admin interface and connection gauges
// ============================================================================
std::vector<admin::ConnectionInfo> Gateway::connections() const {
    std::vector<admin::ConnectionInfo> result;
    if (diameterClientPool_) {
        for (std::size_t i = 0; i < diameterClientPool_->size(); ++i)
            result.push_back(admin::clientInfo(diameterClientPool_->client(i), static_cast<int>(i)));
    }
    if (diameterServer_) {
        int index = 0;
        for (const auto& peer : diameterServer_->peers())
            if (peer) result.push_back(admin::serverInfo(*peer, index++));
    }
    return result;
}

admin::Response Gateway::peerOperation(const admin::PeerOperation& op) {
    const std::string name = op.leg + "/" + std::to_string(op.index);
    std::string done;
    if (op.leg == "client") {
        if (!diameterClientPool_ || op.index >= static_cast<int>(diameterClientPool_->size()))
            return admin::result(404, false, "no connection " + name);
        auto& client = diameterClientPool_->client(op.index);
        if (!op.watchdog.empty()) {
            client.setWatchdogMuted(op.watchdog == "mute");
            done = "watchdog " + op.watchdog;
        } else if (op.action == "close") {
            client.dropConnection();  // reconnects with its backoff
            done = "closed (reconnecting)";
        } else if (op.action == "dpr") {
            client.disconnect(op.cause);  // no reconnection until action=connect
            done = "DPR sent (cause " + std::to_string(op.cause) + "), no reconnection until action=connect";
        } else {  // connect
            client.setReconnectEnabled(true);
            client.connect(config_.diameterPeerHost, config_.diameterPeerPort);
            done = "connecting";
        }
    } else {
        std::shared_ptr<diametercomm::Peer> peer;
        if (diameterServer_) {
            const auto peers = diameterServer_->peers();
            if (op.index < static_cast<int>(peers.size())) peer = peers[op.index];
        }
        if (!peer) return admin::result(404, false, "no connection " + name);
        if (!op.watchdog.empty()) {
            peer->setWatchdogMuted(op.watchdog == "mute");
            done = "watchdog " + op.watchdog;
        } else if (op.action == "close") {
            peer->close();
            done = "closed";
        } else {  // dpr
            peer->disconnect(op.cause);
            done = "DPR sent (cause " + std::to_string(op.cause) + ")";
        }
    }
    LOGWARNING(ert::tracing::Logger::warning(
        ert::tracing::Logger::asString("Fault injection on %s: %s", name.c_str(), done.c_str()), ERT_FILE_LOCATION));
    return admin::result(200, true, name + ": " + done);
}

admin::Response Gateway::setCeaResultCode(int32_t code) {
    if (!diameterServer_) return admin::result(404, false, "no Diameter server leg (--diameter-port 0)");
    diameterServer_->setCeaResultCode(code);
    config_.ceaResultCode = code;  // GET configuration
    const std::string text = code < 0 ? "none" : std::to_string(code);
    LOGWARNING(ert::tracing::Logger::warning(
        ert::tracing::Logger::asString("CEA Result-Code for the next peers: %s", text.c_str()), ERT_FILE_LOCATION));
    return admin::result(200, true, "ceaResultCode: " + text + " (peers connecting from now on)");
}

void Gateway::refreshConnectionGauges() {
    const std::string peer = config_.diameterPeerHost + ":" + std::to_string(config_.diameterPeerPort);
    if (diameterClientPool_ && client_connection_state_gauge_family_ptr_) {
        for (std::size_t i = 0; i < diameterClientPool_->size(); ++i) {
            const auto info = admin::clientInfo(diameterClientPool_->client(i), static_cast<int>(i));
            client_connection_state_gauge_family_ptr_
                ->Add({{"source", config_.productName}, {"connection", std::to_string(i)}, {"peer", peer}})
                .Set(admin::stateValue(info.state));
        }
    }

    // SCTP paths (multihoming): gauge per path and a Warning on every state change
    std::map<std::string, std::string> seen;
    for (const auto& c : connections()) {
        for (const auto& p : c.paths) {
            const std::string key = c.leg + "/" + std::to_string(c.index) + "/" + p.address;
            seen[key] = p.state;
            const auto previous = pathStates_.find(key);
            if (previous == pathStates_.end() || previous->second != p.state) {
                LOGWARNING(ert::tracing::Logger::warning(
                    ert::tracing::Logger::asString("SCTP path of connection %s/%d, peer address %s: %s -> %s%s",
                                                   c.leg.c_str(), c.index, p.address.c_str(),
                                                   previous == pathStates_.end() ? "new" : previous->second.c_str(),
                                                   p.state.c_str(), p.primary ? " (primary)" : ""),
                    ERT_FILE_LOCATION));
            }
            if (sctp_path_state_gauge_family_ptr_) {
                sctp_path_state_gauge_family_ptr_
                    ->Add({{"source", config_.productName},
                           {"leg", c.leg},
                           {"connection", std::to_string(c.index)},
                           {"path", p.address}})
                    .Set(admin::pathStateValue(p.state));
            }
        }
    }
    pathStates_ = std::move(seen);
}

void Gateway::publishCommandNames() {
    if (!metrics_ || commandNames_.empty()) return;
    auto& family = metrics_->addGaugeFamily(
        "h2diagent_diameter_command_info",
        "Request and answer names of each command code of the loaded dictionaries (always 1)", {});
    for (const auto& [code, names] : commandNames_) {
        ert::metrics::labels_t labels = {{"source", config_.productName}, {"command_code", std::to_string(code)}};
        // a side missing in the dictionaries gets no label (an empty value is no label for Prometheus)
        if (!names.request.empty()) labels["request_name"] = names.request;
        if (!names.answer.empty()) labels["answer_name"] = names.answer;
        family.Add(labels).Set(1);
    }
}

void Gateway::scheduleConnectionGauges() {
    if (gaugesStopping_ || !gaugesTimer_) return;
    gaugesTimer_->expires_after(std::chrono::seconds(1));
    gaugesTimer_->async_wait([this](const boost::system::error_code& ec) {
        if (ec || gaugesStopping_) return;  // cancelled (shutdown)
        refreshConnectionGauges();
        scheduleConnectionGauges();
    });
}

void Gateway::startAdminServer() {
    adminServer_ = std::make_unique<nghttp2::asio_http2::server::http2>();
    adminServer_->handle(
        "/", [this](const nghttp2::asio_http2::server::request& req, const nghttp2::asio_http2::server::response& res) {
            // Answer once the request is complete (a PUT may carry a body, ignored).
            // Everything runs on this stream's thread: no foreign thread touches res.
            auto method = std::make_shared<std::string>(req.method());
            auto path = std::make_shared<std::string>(req.uri().path);
            auto query = std::make_shared<std::string>(req.uri().raw_query);
            req.on_data([this, &res, method, path, query](const uint8_t*, std::size_t len) {
                if (len > 0) return;
                const admin::Response answer = admin::handle(
                    *method, *path, *query, [this]() { return connections(); },
                    [this]() { return admin::configurationJson(config_, loadedDictionaries_); },
                    [this](const admin::PeerOperation& op) { return peerOperation(op); },
                    [this](int32_t code) { return setCeaResultCode(code); });
                nghttp2::asio_http2::header_map h;
                h.emplace("content-type", nghttp2::asio_http2::header_value{answer.contentType, false});
                res.write_head(answer.status, h);
                res.end(answer.body);
            });
        });

    boost::system::error_code ec;
    adminServer_->listen_and_serve(ec, "0.0.0.0", std::to_string(config_.adminPort), true);
    if (ec) {
        LOGWARNING(
            ert::tracing::Logger::warning(ert::tracing::Logger::asString("Admin server failed to start on port %d: %s",
                                                                         config_.adminPort, ec.message().c_str()),
                                          ERT_FILE_LOCATION));
        adminServer_.reset();
    } else {
        LOGWARNING(ert::tracing::Logger::warning(
            ert::tracing::Logger::asString("Admin server listening on port %d (/admin/v1)", config_.adminPort),
            ERT_FILE_LOCATION));
    }
}

// ============================================================================
// connectH2Client / scheduleH2ClientReconnect
// HTTP/2 client to h2agent with automatic reconnection. Both run on the
// link thread (the only thread allowed to create/destroy the link session).
// ============================================================================
void Gateway::connectH2Client(H2agentLink& link) {
    if (h2clientStopping_) return;

    link.reconnectPending = false;
    link.connected = false;

    try {
        // Recreating the unique_ptr destroys any previous (dead) session; safe
        // here because we are on the link thread and never inside the session's
        // own callback (reconnection is deferred via the timer).
        link.session = std::make_unique<nghttp2::asio_http2::client::session>(link.io, config_.h2agentHost,
                                                                              std::to_string(config_.h2agentPort));
    } catch (const std::exception& e) {
        LOGWARNING(ert::tracing::Logger::warning(
            ert::tracing::Logger::asString("Failed to create HTTP/2 client %zu: %s", link.index, e.what()),
            ERT_FILE_LOCATION));
        scheduleH2ClientReconnect(link);
        return;
    }

    H2agentLink* l = &link;
    link.session->on_connect([this, l](auto) {
        LOGWARNING(ert::tracing::Logger::warning(
            ert::tracing::Logger::asString("HTTP/2 client %zu connected to %s:%d", l->index,
                                           config_.h2agentHost.c_str(), config_.h2agentPort),
            ERT_FILE_LOCATION));
        l->connected = true;
        l->reconnectBackoff = h2clientReconnectInitial_;  // reset backoff on success
    });

    link.session->on_error([this, l](const boost::system::error_code& ec) {
        LOGWARNING(ert::tracing::Logger::warning(
            ert::tracing::Logger::asString("HTTP/2 client %zu error to %s:%d: %s", l->index,
                                           config_.h2agentHost.c_str(), config_.h2agentPort, ec.message().c_str()),
            ERT_FILE_LOCATION));
        l->connected = false;
        scheduleH2ClientReconnect(*l);
    });
}

void Gateway::scheduleH2ClientReconnect(H2agentLink& link) {
    if (h2clientStopping_) return;
    if (link.reconnectPending) return;  // a reconnection is already armed
    if (!link.reconnectTimer) return;

    link.reconnectPending = true;
    const auto delay = link.reconnectBackoff;

    LOGWARNING(ert::tracing::Logger::warning(
        ert::tracing::Logger::asString("Reconnecting HTTP/2 client %zu to h2agent in %lld ms", link.index,
                                       static_cast<long long>(delay.count())),
        ERT_FILE_LOCATION));

    H2agentLink* l = &link;
    link.reconnectTimer->expires_after(delay);
    link.reconnectTimer->async_wait([this, l](const boost::system::error_code& ec) {
        if (ec) return;  // timer cancelled (shutdown)
        if (h2clientStopping_) return;
        connectH2Client(*l);
    });

    // Exponential backoff, capped at the configured maximum.
    link.reconnectBackoff = std::min(link.reconnectBackoff * 2, h2clientReconnectMax_);
}

Gateway::H2agentLink* Gateway::pickH2agentLink() {
    std::vector<bool> connected;
    connected.reserve(h2links_.size());
    for (const auto& link : h2links_) connected.push_back(link->connected.load());
    const std::size_t i = helpers::pickConnected(connected, h2linkCursor_);
    return i == helpers::NoServerConnection ? nullptr : h2links_[i].get();
}

// ============================================================================
// stop
// ============================================================================
void Gateway::stop() {
    LOGWARNING(ert::tracing::Logger::warning("Stopping h2diagent gateway", ERT_FILE_LOCATION));

    // Prevent any in-flight/scheduled HTTP/2 client reconnection from recreating
    // the session while we tear it down.
    h2clientStopping_ = true;

    gaugesStopping_ = true;
    if (gaugesTimer_) gaugesTimer_->cancel();

    if (adminServer_) {
        adminServer_->stop();
        adminServer_->join();
        adminServer_.reset();
    }

    // Client threads first: their cross-leg callbacks reach the server leg.
    if (diameterClientPool_) {
        diameterClientPool_->disconnectAll(0);
        // Join the client threads: no client handler runs from now on.
        if (diameterIo_) diameterIo_->stop();
    }

    if (diameterServer_) {
        diameterServer_->shutdown(0);
        diameterServer_.reset();
    }

    if (h2server_) {
        h2server_->stop();
        h2server_->join();
        h2server_.reset();
    }

    for (auto& link : h2links_) {
        if (link->session) {
            link->session->shutdown();
            link->session.reset();
        }
        if (link->work) {
            link->work.reset();  // release work guard
            link->io.stop();
        }
        if (link->thread.joinable()) link->thread.join();
        // The link thread is stopped and joined: safe to destroy its reconnect timer.
        link->reconnectTimer.reset();
    }
    h2links_.clear();
    gaugesTimer_.reset();

    // Last, once no thread can reach them (the HTTP/2 server sends through the
    // clients, the links post the inbound answers to the client contexts): the
    // clients, then the io_contexts their sockets and timers belong to.
    diameterClientPool_.reset();
    diameterIo_.reset();

    if (metrics_) {
        delete metrics_;
        metrics_ = nullptr;
    }
}

// ============================================================================
// sendDiameterAnswer - route an answer back on the originating leg
// ============================================================================
void Gateway::sendDiameterAnswer(const std::shared_ptr<diametercomm::Peer>& peer, diametercomm::Peer::Buffer&& answer,
                                 bool fromClient, diametercomm::DiameterClient* originatingClient) {
    if (fromClient) {
        // Server-initiated request (e.g. RAR) received on a client connection:
        // reply on the SAME connection via the exact client that received it
        // (increments that client's answers_sent metric).
        if (originatingClient) originatingClient->sendAnswer(std::move(answer));
        return;
    }
    // Classic inbound on the server leg: reply through the accepted peer.
    if (diameterServer_) diameterServer_->sendAnswer(peer, std::move(answer));
}

// ============================================================================
// sendUnableToComply - minimal 5012 answer for an inbound request
// ============================================================================
void Gateway::sendUnableToComply(const std::shared_ptr<diametercomm::Peer>& peer, bool fromClient,
                                 diametercomm::DiameterClient* originatingClient, uint32_t commandCode, uint32_t appId,
                                 uint32_t hbh, uint32_t e2e, const std::string& sessionId) {
    const auto& dict = getDictionary(appId);
    nlohmann::json errorJson = {{"Result-Code", 5012},
                                {"Origin-Host", config_.originHost},
                                {"Origin-Realm", config_.originRealm},
                                {"_header",
                                 {{"version", 1},
                                  {"flags", 0},
                                  {"command-code", commandCode},
                                  {"request", false},
                                  {"application-id", appId},
                                  {"hop-by-hop-id", hbh},
                                  {"end-to-end-id", e2e}}}};
    // Session-Id echoed from the request (when known) so the peer can
    // correlate the error answer with its session.
    if (!sessionId.empty()) errorJson["Session-Id"] = sessionId;
    try {
        diametercodec::codec::Message answerMsg = diametercodec::codec::Message::fromJson(errorJson, dict);
        diametercodec::core::Buffer encoded = answerMsg.encode(dict);
        sendDiameterAnswer(peer, std::move(encoded), fromClient, originatingClient);
    } catch (const std::exception& e) {
        LOGWARNING(ert::tracing::Logger::warning(
            ert::tracing::Logger::asString("Failed to build DIAMETER_UNABLE_TO_COMPLY answer: %s", e.what()),
            ERT_FILE_LOCATION));
    }
}

// ============================================================================
// onDiameterRequest - Inbound: Diameter -> JSON -> HTTP/2 -> h2agent
// ============================================================================
void Gateway::onDiameterRequest(std::shared_ptr<diametercomm::Peer> peer, diametercomm::Peer::Buffer&& msg,
                                bool fromClient, diametercomm::DiameterClient* originatingClient) {
    if (msg.size() < 20) {
        LOGWARNING(
            ert::tracing::Logger::warning("Received malformed Diameter message (< 20 bytes)", ERT_FILE_LOCATION));
        return;
    }

    // Extract header fields for routing and correlation
    uint32_t commandCode = extractCommandCode(msg);
    uint32_t appId = extractApplicationId(msg);
    uint32_t hbh = extractHopByHop(msg);
    uint32_t e2e = extractEndToEnd(msg);
    bool reqFlag = isRequest(msg);

    // Guard: only requests are forwarded to h2agent. An answer here would make
    // the gateway build an answer to an answer. diametercomm already drops
    // uncorrelated answers on both legs; this protects any other path.
    if (!reqFlag) {
        LOGWARNING(ert::tracing::Logger::warning(
            ert::tracing::Logger::asString("Dropping Diameter answer delivered as inbound request: cmd=%u app=%u "
                                           "hbh=0x%08x e2e=0x%08x",
                                           commandCode, appId, hbh, e2e),
            ERT_FILE_LOCATION));
        return;
    }

    std::string interface = appIdToInterface(appId);
    std::string command = commandCodeToName(commandCode);

    LOGINFORMATIONAL(ert::tracing::Logger::informational(
        ert::tracing::Logger::asString("Inbound Diameter %s %s/%s (%d bytes) hbh=0x%08x e2e=0x%08x",
                                       reqFlag ? "request" : "answer", interface.c_str(), command.c_str(),
                                       (int)msg.size(), hbh, e2e),
        ERT_FILE_LOCATION));

    // 1. Decode Diameter binary -> codec::Message -> JSON
    // A message that cannot be decoded (bad AVP length, truncated, wrong data
    // size...) is still forwarded, as {_raw, _decodeError, _header}, so the
    // provision decides the answer (e.g. 5014/5004) instead of a silent drop.
    const auto& dict = getDictionary(appId);
    nlohmann::json jsonBody;
    try {
        diametercodec::codec::Message diameterMsg;
        diameterMsg.decode(msg.data(), msg.size(), dict);
        jsonBody = diameterMsg.toJson(dict, decodeOptions_);
    } catch (const std::exception& e) {
        LOGWARNING(ert::tracing::Logger::warning(
            ert::tracing::Logger::asString("Failed to decode Diameter message (forwarded as _raw): %s", e.what()),
            ERT_FILE_LOCATION));
        jsonBody = helpers::undecodedMessageJson(msg, e.what());
    }

    LOGDEBUG(ert::tracing::Logger::debug(
        ert::tracing::Logger::asString("Diameter -> JSON: %s", jsonBody.dump().c_str()), ERT_FILE_LOCATION));

    // 2. Build HTTP/2 POST to h2agent. The Session-Id is read raw from the wire
    // (not from the decoded JSON), so it is also available for undecodable
    // messages; it makes the URI per session (h2agent state machine per session)
    // and is echoed in the 5012 answer.
    std::string sessionId = helpers::extractSessionId(msg);
    std::string path = helpers::inboundRequestPath(interface, command, sessionId);
    std::string fullUri = "http://" + config_.h2agentHost + ":" + std::to_string(config_.h2agentPort) + path;
    std::string bodyStr = jsonBody.dump();

    // 3. Send HTTP/2 request to h2agent and handle response.
    // Pick a connected link by its atomic only: the session pointer is mutated on
    // the link thread (reconnection), so it must not be dereferenced from this
    // (Diameter) thread. The null-check on the session is done inside the posted
    // lambda, which runs on the link thread.
    auto peerPtr = peer;  // capture for lambda
    H2agentLink* link = pickH2agentLink();

    // Where the answer is built and the inbound timer runs: the thread of the
    // connection the request came on (a pooled client has its own io_context),
    // so the answers of different connections do not share one scheduler. The
    // server leg runs on io_.
    boost::asio::io_context* replyIo = &io_;
    if (fromClient && originatingClient && diameterClientPool_) {
        if (auto* io = diameterClientPool_->contextOf(originatingClient)) replyIo = io;
    }

    // h2agent unreachable: answer 5012 now instead of leaving the peer to time out.
    if (!link) {
        LOGWARNING(ert::tracing::Logger::warning(
            "HTTP/2 client not connected to h2agent, sending DIAMETER_UNABLE_TO_COMPLY", ERT_FILE_LOCATION));
        sendUnableToComply(peerPtr, fromClient, originatingClient, commandCode, appId, hbh, e2e, sessionId);
        return;
    }

    nghttp2::asio_http2::header_map h;
    h.emplace("content-type", nghttp2::asio_http2::header_value{"application/json", false});
    h.emplace("x-diameter-command-code", nghttp2::asio_http2::header_value{std::to_string(commandCode), false});
    h.emplace("x-diameter-application-id", nghttp2::asio_http2::header_value{std::to_string(appId), false});
    h.emplace("x-diameter-hop-by-hop", nghttp2::asio_http2::header_value{std::to_string(hbh), false});
    h.emplace("x-diameter-end-to-end", nghttp2::asio_http2::header_value{std::to_string(e2e), false});
    h.emplace("x-diameter-flags", nghttp2::asio_http2::header_value{std::to_string(msg[4]), false});

    // Post submit to the session's io_service to avoid nghttp2 re-entrancy assert
    auto h_ptr = std::make_shared<nghttp2::asio_http2::header_map>(std::move(h));
    auto bodyStr_ptr = std::make_shared<std::string>(std::move(bodyStr));

    boost::asio::post(link->io, [this, link, peerPtr, fromClient, originatingClient, hbh, e2e, commandCode, appId,
                                 h_ptr, bodyStr_ptr, sessionId, replyIo, fullUri_copy = std::move(fullUri)]() {
        // Not forwarded: answer 5012 from the Diameter io_context (where the
        // other answers are sent from), not from this HTTP/2 client thread.
        auto unableToComply = [this, peerPtr, fromClient, originatingClient, commandCode, appId, hbh, e2e, sessionId,
                               replyIo]() {
            boost::asio::post(
                *replyIo, [this, peerPtr, fromClient, originatingClient, commandCode, appId, hbh, e2e, sessionId]() {
                    sendUnableToComply(peerPtr, fromClient, originatingClient, commandCode, appId, hbh, e2e, sessionId);
                });
        };
        if (!link->session) {
            LOGWARNING(ert::tracing::Logger::warning(
                "HTTP/2 client session not available (reconnecting), sending DIAMETER_UNABLE_TO_COMPLY",
                ERT_FILE_LOCATION));
            unableToComply();
            return;
        }
        boost::system::error_code ec;
        auto req = link->session->submit(ec, "POST", fullUri_copy, *bodyStr_ptr, std::move(*h_ptr));

        if (ec || !req) {
            LOGWARNING(ert::tracing::Logger::warning(
                ert::tracing::Logger::asString(
                    "Failed to submit HTTP/2 request (%s), sending DIAMETER_UNABLE_TO_COMPLY", ec.message().c_str()),
                ERT_FILE_LOCATION));
            unableToComply();
            return;
        }

        if (metrics_) {
            auto& counter =
                h2_client_requests_sent_counter_family_ptr_->Add({{"source", config_.productName}, {"method", "POST"}});
            counter.Increment();
        }

        // 4. On response: JSON -> Diameter answer -> send back to peer
        auto responseBody = std::make_shared<std::string>();
        auto timedOut = std::make_shared<std::atomic<bool>>(false);

        // Inbound timeout: if h2agent doesn't respond in time, send DIAMETER_UNABLE_TO_COMPLY
        auto timer = std::make_shared<boost::asio::steady_timer>(*replyIo);
        timer->expires_after(std::chrono::milliseconds(config_.diameterTimeoutMs));
        timer->async_wait([this, timer, timedOut, peerPtr, fromClient, originatingClient, hbh, e2e, commandCode, appId,
                           sessionId](const boost::system::error_code& ec) {
            if (ec) return;                        // cancelled (response arrived in time)
            if (timedOut->exchange(true)) return;  // already handled

            LOGWARNING(ert::tracing::Logger::warning(
                ert::tracing::Logger::asString(
                    "Inbound timeout (%u ms) for command %u, sending DIAMETER_UNABLE_TO_COMPLY",
                    config_.diameterTimeoutMs, commandCode),
                ERT_FILE_LOCATION));

            sendUnableToComply(peerPtr, fromClient, originatingClient, commandCode, appId, hbh, e2e, sessionId);
        });

        req->on_response([this, peerPtr, fromClient, originatingClient, hbh, e2e, commandCode, appId, responseBody,
                          timedOut, timer, sessionId, replyIo](const nghttp2::asio_http2::client::response& res) {
            int statusCode = res.status_code();

            res.on_data([this, peerPtr, fromClient, originatingClient, hbh, e2e, commandCode, appId, responseBody,
                         timedOut, timer, statusCode, sessionId, replyIo](const uint8_t* data, std::size_t len) {
                if (len > 0) {
                    responseBody->append(reinterpret_cast<const char*>(data), len);
                    return;
                }

                // End of response body - post processing outside nghttp2 callback to avoid re-entrancy
                boost::asio::post(*replyIo, [this, peerPtr, fromClient, originatingClient, hbh, e2e, commandCode, appId,
                                             responseBody, timedOut, timer, statusCode, sessionId]() {
                    timer->cancel();  // cancel the timeout
                    // Exactly one answer: an expiry already queued when cancelled
                    // would otherwise send a 5012 on top of this answer.
                    if (timedOut->exchange(true)) return;

                    LOGINFORMATIONAL(ert::tracing::Logger::informational(
                        ert::tracing::Logger::asString("h2agent responded %d (%zu bytes)", statusCode,
                                                       responseBody->size()),
                        ERT_FILE_LOCATION));

                    if (metrics_) {
                        auto& counter = h2_client_responses_received_counter_family_ptr_->Add(
                            {{"source", config_.productName},
                             {"method", "POST"},
                             {"status_code", std::to_string(statusCode)}});
                        counter.Increment();
                    }

                    if (statusCode != 200 || responseBody->empty()) {
                        LOGWARNING(ert::tracing::Logger::warning(
                            ert::tracing::Logger::asString("h2agent returned non-200 or empty: %d", statusCode),
                            ERT_FILE_LOCATION));

                        // Send DIAMETER_UNABLE_TO_COMPLY (5012)
                        sendUnableToComply(peerPtr, fromClient, originatingClient, commandCode, appId, hbh, e2e,
                                           sessionId);
                        return;
                    }

                    // 5. Parse JSON response -> Diameter answer
                    try {
                        nlohmann::json respJson = nlohmann::json::parse(*responseBody);

                        LOGDEBUG(ert::tracing::Logger::debug(
                            ert::tracing::Logger::asString("JSON -> Diameter: %s", responseBody->c_str()),
                            ERT_FILE_LOCATION));

                        // Negative testing: '_raw' answer sent verbatim (only
                        // zero hop-by-hop/end-to-end are filled from the request).
                        auto itRaw = respJson.find("_raw");
                        if (itRaw != respJson.end()) {
                            if (!itRaw->is_string()) throw std::runtime_error("'_raw' must be a hex string");
                            diametercomm::Peer::Buffer rawAnswer;
                            std::string err;
                            if (!helpers::rawMessageFromHex(itRaw->get<std::string>(), hbh, e2e, rawAnswer, err))
                                throw std::runtime_error(err);
                            LOGINFORMATIONAL(ert::tracing::Logger::informational(
                                ert::tracing::Logger::asString("Sending raw Diameter answer (%zu bytes) hbh=0x%08x",
                                                               rawAnswer.size(), hbh),
                                ERT_FILE_LOCATION));
                            sendDiameterAnswer(peerPtr, std::move(rawAnswer), fromClient, originatingClient);
                            return;
                        }

                        // Inject _header for the answer if not present
                        if (!respJson.contains("_header")) {
                            respJson["_header"] = {{"version", 1},
                                                   {"flags", 0},  // answer (no R-bit)
                                                   {"command-code", commandCode},
                                                   {"request", false},
                                                   {"application-id", appId},
                                                   {"hop-by-hop-id", hbh},
                                                   {"end-to-end-id", e2e}};
                        }

                        const auto& dict = getDictionary(appId);
                        diametercodec::codec::Message answerMsg =
                            diametercodec::codec::Message::fromJson(respJson, dict);

                        // 6. Encode and send Diameter answer back on the originating leg
                        diametercodec::core::Buffer encoded = answerMsg.encode(dict);

                        LOGINFORMATIONAL(ert::tracing::Logger::informational(
                            ert::tracing::Logger::asString("Sending Diameter answer (%zu bytes) hbh=0x%08x",
                                                           encoded.size(), hbh),
                            ERT_FILE_LOCATION));

                        sendDiameterAnswer(peerPtr, std::move(encoded), fromClient, originatingClient);

                    } catch (const std::exception& e) {
                        // Do not leave the peer waiting for an answer that never comes.
                        LOGWARNING(ert::tracing::Logger::warning(
                            ert::tracing::Logger::asString(
                                "Failed to build Diameter answer, sending DIAMETER_UNABLE_TO_COMPLY: %s", e.what()),
                            ERT_FILE_LOCATION));
                        sendUnableToComply(peerPtr, fromClient, originatingClient, commandCode, appId, hbh, e2e,
                                           sessionId);
                    }
                });  // end post(*replyIo) for response processing
            });
        });
    });  // end io_service().post()
}

// ============================================================================
// onH2agentOutboundRequest - Outbound: h2agent -> JSON -> Diameter -> Server
// ============================================================================
void Gateway::onH2agentOutboundRequest(
    const std::string& method, const std::string& uri, const std::string& body,
    const nghttp2::asio_http2::header_map& headers,
    std::function<void(int, const std::string&, const nghttp2::asio_http2::header_map&)> respond) {
    LOGINFORMATIONAL(ert::tracing::Logger::informational(
        ert::tracing::Logger::asString("Outbound trigger: %s %s (%zu bytes)", method.c_str(), uri.c_str(), body.size()),
        ERT_FILE_LOCATION));

    const bool peerReady = outboundOnServerLeg() ? diameterServer_->activePeerCount() > 0
                                                 : (diameterClientPool_ && diameterClientPool_->anyReady());
    if (!peerReady) {
        LOGWARNING(
            ert::tracing::Logger::warning("Diameter peer not connected for outbound request", ERT_FILE_LOCATION));
        // Gateway-to-upstream failure: no open Diameter peer to the stack. Fail fast with
        // 502 Bad Gateway (502 = upstream unreachable; 503 is reserved for the gateway's
        // own overload). The x-diameter-peer-state header reports the cause so the director
        // can react. The gateway stays policy-free: it does NOT emit any authoritative
        // Retry-After hint; the retry/abort policy belongs entirely to the client flow.
        nghttp2::asio_http2::header_map peerDownHeaders;
        peerDownHeaders.emplace("x-diameter-peer-state", nghttp2::asio_http2::header_value{"closed", false});
        respond(502, R"({"error":"Diameter peer not connected","peerState":"closed"})", peerDownHeaders);
        return;
    }

    if (body.empty()) {
        respond(400, R"({"error":"Empty request body"})", {});
        return;
    }

    // 1. Parse JSON body -> Diameter request
    uint32_t commandCode = 0;
    uint32_t appId = 0;
    try {
        nlohmann::json reqJson = nlohmann::json::parse(body);

        LOGDEBUG(ert::tracing::Logger::debug(
            ert::tracing::Logger::asString("Outbound JSON -> Diameter: %s", body.c_str()), ERT_FILE_LOCATION));

        // Negative testing: '_raw' request sent verbatim (zero hop-by-hop and
        // end-to-end are assigned by the Diameter client as usual).
        auto itRaw = reqJson.find("_raw");
        if (itRaw != reqJson.end()) {
            diametercomm::Peer::Buffer rawRequest;
            std::string err;
            if (!itRaw->is_string() || !helpers::rawMessageFromHex(itRaw->get<std::string>(), 0, 0, rawRequest, err)) {
                if (err.empty()) err = "'_raw' must be a hex string";
                respond(400, helpers::errorBody("Invalid _raw: " + err), {});
                return;
            }
            LOGINFORMATIONAL(ert::tracing::Logger::informational(
                ert::tracing::Logger::asString("Sending raw Diameter request (%zu bytes) to peer", rawRequest.size()),
                ERT_FILE_LOCATION));
            uint32_t rawAppId = helpers::extractApplicationId(rawRequest);
            // no json to read a Destination-Host from: any peer of the server leg
            sendOutbound(std::move(rawRequest), rawAppId, {}, "", respond);
            return;
        }

        // Inject _header from URI path if not present
        // URI format: /diameter/<interface>/<command>[/<anything>] (e.g. a
        // per-session suffix, same shape as the inbound URIs; ignored here).
        if (!reqJson.contains("_header")) {
            helpers::parseUri(uri, appId, commandCode);

            reqJson["_header"] = {
                {"version", 1},
                {"flags", 0x80},  // R-bit set (request)
                {"command-code", commandCode},
                {"request", true},
                {"application-id", appId},
                {"hop-by-hop-id", 0},  // will be assigned by peer
                {"end-to-end-id", 0}   // will be assigned by peer
            };
        } else if (reqJson["_header"].is_object()) {
            // Explicit header: select the dictionary by its application-id
            // (multi-stack), not the default one.
            appId = reqJson["_header"].value("application-id", 0u);
        }

        const auto& dict = getDictionary(appId);
        diametercodec::codec::Message diameterReq = diametercodec::codec::Message::fromJson(reqJson, dict);

        // 2. Encode to binary
        diametercodec::core::Buffer encoded = diameterReq.encode(dict);

        LOGINFORMATIONAL(ert::tracing::Logger::informational(
            ert::tracing::Logger::asString("Sending Diameter request (%zu bytes) to peer", encoded.size()),
            ERT_FILE_LOCATION));

        // Optional additional metric labels: for each configured AVP name, read
        // its value from the outbound JSON (stringified) under a sanitized
        // Prometheus key. diametercomm attaches them to the client metrics and
        // reuses the same values for the correlated answer. (application_id is
        // added by diametercomm itself from the message header.)
        ert::metrics::labels_t additionalLabels;
        for (const auto& avpName : config_.metricsAdditionalLabelAvps) {
            auto itAvp = reqJson.find(avpName);
            if (itAvp == reqJson.end() || itAvp->is_null()) continue;
            std::string value;
            if (itAvp->is_string())
                value = itAvp->get<std::string>();
            else if (itAvp->is_number_integer())
                value = std::to_string(itAvp->get<long long>());
            else if (itAvp->is_number_unsigned())
                value = std::to_string(itAvp->get<unsigned long long>());
            else if (itAvp->is_number_float())
                value = std::to_string(itAvp->get<double>());
            else
                value = itAvp->dump();
            additionalLabels[sanitizeLabelKey(avpName)] = std::move(value);
        }

        // 3. Send (answer, timeout and send failure all respond to h2agent). The
        // Destination-Host only routes on the server leg (no client leg).
        std::string destinationHost;
        auto itDest = reqJson.find("Destination-Host");
        if (itDest != reqJson.end() && itDest->is_string()) destinationHost = itDest->get<std::string>();
        sendOutbound(std::move(encoded), appId, additionalLabels, destinationHost, respond);

    } catch (const std::exception& e) {
        LOGWARNING(ert::tracing::Logger::warning(
            ert::tracing::Logger::asString("Failed to parse outbound JSON: %s", e.what()), ERT_FILE_LOCATION));
        respond(400, helpers::errorBody(std::string("Invalid JSON: ") + e.what()), {});
    }
}

// ============================================================================
// sendOutbound - send an encoded request and ALWAYS respond to the HTTP/2 client
// ============================================================================
void Gateway::sendOutbound(diametercomm::Peer::Buffer&& encoded, uint32_t appId,
                           const ert::metrics::labels_t& additionalLabels, const std::string& destinationHost,
                           OutboundRespond respond) {
    if (outboundOnServerLeg()) {
        sendOutboundServerLeg(std::move(encoded), appId, additionalLabels, destinationHost, std::move(respond));
        return;
    }

    // Pooled Diameter client (round-robin, preferring a ready connection). The
    // answer normally returns on the SAME client (per-connection correlation);
    // cross-leg / end-to-end fallbacks are handled by diametercomm + the
    // unmatched-answer callbacks wired in start().
    diametercomm::DiameterClient* client = diameterClientPool_ ? diameterClientPool_->pickReady() : nullptr;
    if (!client) {
        LOGWARNING(ert::tracing::Logger::warning("No ready Diameter connection in the pool for outbound request",
                                                 ERT_FILE_LOCATION));
        // Peer-down condition (readiness lost between the entry check and picking
        // a connection): fail fast with 502 + diagnostic header, policy-free.
        nghttp2::asio_http2::header_map peerDownHeaders;
        peerDownHeaders.emplace("x-diameter-peer-state", nghttp2::asio_http2::header_value{"closed", false});
        respond(502, R"({"error":"Diameter peer not connected","peerState":"closed"})", peerDownHeaders);
        return;
    }

    uint32_t timeoutMs = config_.diameterTimeoutMs;
    // Exactly one of answer / timeout fires (diametercomm removes the pending
    // entry under lock); a refused send fires neither and returns 0.
    uint32_t hbh = client->send(
        std::move(encoded),
        [this, respond, appId](const diametercomm::Peer::Buffer& answerMsg) {
            respondOutboundAnswer(appId, answerMsg, respond);
        },
        timeoutMs, additionalLabels,
        [respond, timeoutMs](uint32_t timedOutHbh) {
            respond(504,
                    helpers::errorBody("Diameter answer timeout",
                                       {{"hopByHop", helpers::hexId(timedOutHbh)}, {"timeoutMs", timeoutMs}}),
                    {});
        });

    if (hbh == 0) {
        bool peerDown = !client->isReady();
        LOGWARNING(ert::tracing::Logger::warning(
            ert::tracing::Logger::asString("Diameter send failed (peer %s)", peerDown ? "closed" : "open"),
            ERT_FILE_LOCATION));
        nghttp2::asio_http2::header_map h;
        if (peerDown) h.emplace("x-diameter-peer-state", nghttp2::asio_http2::header_value{"closed", false});
        respond(502, helpers::errorBody("Diameter send failed"), h);
    }
}

// ============================================================================
// sendOutboundServerLeg - server-initiated request (no client leg configured)
// ============================================================================
void Gateway::sendOutboundServerLeg(diametercomm::Peer::Buffer&& encoded, uint32_t appId,
                                    const ert::metrics::labels_t& additionalLabels, const std::string& destinationHost,
                                    OutboundRespond respond) {
    // Snapshot of the server leg: peers connect and leave concurrently, so the
    // choice is made over one copy and the chosen peer is kept alive by its
    // shared_ptr (a peer closed meanwhile refuses the send: 502 below).
    const auto peers = diameterServer_->peers();
    std::vector<helpers::ServerConnection> connections;
    connections.reserve(peers.size());
    for (const auto& peer : peers) {
        connections.push_back({peer && peer->state() == diametercomm::Peer::State::Open,
                               peer ? peer->remoteOriginHost() : std::string()});
    }
    const std::size_t index = helpers::pickServerConnection(connections, destinationHost, serverLegCursor_);
    if (index == helpers::NoServerConnection) {
        LOGWARNING(ert::tracing::Logger::warning(
            ert::tracing::Logger::asString("No open server-leg connection for outbound request (Destination-Host '%s')",
                                           destinationHost.c_str()),
            ERT_FILE_LOCATION));
        // No connected peer, or none with that Destination-Host: never send it to
        // another node. Same 502 contract as the client leg.
        nghttp2::asio_http2::header_map peerDownHeaders;
        peerDownHeaders.emplace("x-diameter-peer-state", nghttp2::asio_http2::header_value{"closed", false});
        nlohmann::json extra = {{"peerState", "closed"}};
        if (!destinationHost.empty()) extra["destinationHost"] = destinationHost;
        respond(502, helpers::errorBody("Diameter peer not connected", extra), peerDownHeaders);
        return;
    }
    const std::shared_ptr<diametercomm::Peer>& peer = peers[index];

    uint32_t timeoutMs = config_.diameterTimeoutMs;
    // Same contract as the client leg: exactly one of answer / timeout fires; a
    // refused send fires neither and returns 0. The answer (e.g. RAA) is
    // correlated by hop-by-hop on this server, or recovered from the client leg.
    uint32_t hbh = diameterServer_->sendRequest(
        peer, std::move(encoded),
        [this, respond, appId](const diametercomm::Peer::Buffer& answerMsg) {
            respondOutboundAnswer(appId, answerMsg, respond);
        },
        timeoutMs, additionalLabels,
        [respond, timeoutMs](uint32_t timedOutHbh) {
            respond(504,
                    helpers::errorBody("Diameter answer timeout",
                                       {{"hopByHop", helpers::hexId(timedOutHbh)}, {"timeoutMs", timeoutMs}}),
                    {});
        });

    if (hbh == 0) {
        bool peerDown = peer->state() != diametercomm::Peer::State::Open;
        LOGWARNING(ert::tracing::Logger::warning(
            ert::tracing::Logger::asString("Diameter server-leg send failed (peer %s)", peerDown ? "closed" : "open"),
            ERT_FILE_LOCATION));
        nghttp2::asio_http2::header_map h;
        if (peerDown) h.emplace("x-diameter-peer-state", nghttp2::asio_http2::header_value{"closed", false});
        respond(502, helpers::errorBody("Diameter send failed"), h);
    }
}

// ============================================================================
// respondOutboundAnswer - Diameter answer -> JSON -> HTTP/2 response
// ============================================================================
void Gateway::respondOutboundAnswer(uint32_t appId, const diametercomm::Peer::Buffer& answerMsg,
                                    const OutboundRespond& respond) {
    try {
        const auto& dict = getDictionary(appId);
        diametercodec::codec::Message answer;
        answer.decode(answerMsg.data(), answerMsg.size(), dict);

        nlohmann::json respJson = answer.toJson(dict, decodeOptions_);
        std::string respStr = respJson.dump();

        LOGINFORMATIONAL(ert::tracing::Logger::informational(
            ert::tracing::Logger::asString("Diameter answer -> JSON response (%zu bytes)", respStr.size()),
            ERT_FILE_LOCATION));

        respond(200, respStr, {});

    } catch (const std::exception& e) {
        LOGWARNING(ert::tracing::Logger::warning(
            ert::tracing::Logger::asString("Failed to decode Diameter answer: %s", e.what()), ERT_FILE_LOCATION));
        // Raw bytes + decoder error let the director assert malformed answers.
        respond(
            502,
            helpers::errorBody("Failed to decode Diameter answer", helpers::undecodedMessageJson(answerMsg, e.what())),
            {});
    }
}

// ============================================================================
// Helpers
// ============================================================================
std::string Gateway::getInterfaceName(uint32_t appId) const { return appIdToInterface(appId); }

std::string Gateway::getCommandName(uint32_t commandCode, bool isReq) const {
    std::string name = commandCodeToName(commandCode);
    if (!isReq && name.size() >= 1) {
        // Change last char: CCR->CCA, AAR->AAA, etc.
        name.back() = 'A';
    }
    return name;
}

}  // namespace h2diagent
}  // namespace ert
