/*
C++ HTTP/2 - DIAMETER Gateway Service (translation agent)
https://github.com/testillano/h2diagent
Licensed under the MIT License. Copyright (c) 2024 Eduardo Ramos
*/

/**
 * @file Admin.hpp
 * @brief Admin interface (/admin/v1): documents and request routing.
 *
 * The admin HTTP/2 server (--admin-port) is a thin transport over handle():
 * every answer is built here from snapshots given by the gateway, so the
 * routing and the documents are unit-tested without sockets.
 *
 *   GET /admin/v1/health                  200 {"status":"healthy"}
 *   GET /admin/v1/peers                   200 {"connections":[...]}
 *   GET /admin/v1/configuration           200 running options
 *   GET /admin/v1/logging                 200 current level (text)
 *   PUT /admin/v1/logging?level=<level>   200 / 400
 *
 * Base protocol fault injection (tests of the peer robustness):
 *   PUT /admin/v1/peers/<leg>/<index>?watchdog=mute|answer
 *   PUT /admin/v1/peers/<leg>/<index>?action=close|dpr[&cause=<cause>]|connect
 *   PUT /admin/v1/configuration?ceaResultCode=<code>|none
 *
 * Another method on a known resource is 405; an unknown path is 404. The
 * interface is not authenticated (as the h2agent one).
 */

#pragma once

#include <ert/diametercomm/DiameterClient.hpp>
#include <ert/diametercomm/Peer.hpp>
#include <ert/h2diagent/Gateway.hpp>
#include <ert/h2diagent/helpers.hpp>
#include <ert/tracing/Logger.hpp>
#include <functional>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>
#include <vector>

namespace ert {
namespace h2diagent {
namespace admin {

/** One Diameter connection, as listed by GET /admin/v1/peers. */
struct ConnectionInfo {
    std::string leg;  // "client" (opened by the gateway) | "server" (accepted)
    int index{0};     // client: pool position; server: listing position
    std::string transport;
    std::string state;  // closed | reconnecting | waitCEA | waitCER | open | closing
    std::string localAddress;
    std::string peerAddress;
    std::string peerOriginHost;
    std::string peerOriginRealm;
    std::string watchdog;  // "answer" | "mute" (empty: no connection)
    // SCTP: peer addresses (paths) with their state and the primary one, and the
    // local addresses (multihoming); empty for TCP
    std::vector<diametercomm::sctp::PathInfo> paths{};
    std::vector<std::string> localAddresses{};
};

/** Gauge value of an SCTP path state (h2diagent_diameter_sctp_path_state). */
inline int pathStateValue(const std::string& state) {
    if (state == "active") return 1;
    if (state == "unconfirmed") return 2;
    if (state == "potentiallyFailed") return 3;
    return 0;  // inactive, unknown
}

/** A fault injection on one connection (PUT /admin/v1/peers/<leg>/<index>). */
struct PeerOperation {
    std::string leg;       // client | server
    int index{0};          // as listed by GET peers
    std::string watchdog;  // "" | mute | answer
    std::string action;    // "" | close | dpr | connect
    uint32_t cause{0};     // Disconnect-Cause of a dpr: 0 REBOOTING, 1 BUSY, 2 DO_NOT_WANT_TO_TALK_TO_YOU
};

/** Disconnect-Cause by name (RFC 6733 5.4.3); false when unknown. */
inline bool disconnectCause(const std::string& name, uint32_t& cause) {
    if (name.empty() || name == "REBOOTING")
        cause = 0;
    else if (name == "BUSY")
        cause = 1;
    else if (name == "DO_NOT_WANT_TO_TALK_TO_YOU")
        cause = 2;
    else
        return false;
    return true;
}

inline std::string transportName(diametercomm::Transport t) {
    return t == diametercomm::Transport::SCTP ? "sctp" : "tcp";
}

/** State name; a closed client connection with a reconnection armed is "reconnecting". */
inline std::string stateName(diametercomm::Peer::State s, bool reconnecting = false) {
    switch (s) {
        case diametercomm::Peer::State::Open:
            return "open";
        case diametercomm::Peer::State::WaitCEA:
            return "waitCEA";
        case diametercomm::Peer::State::WaitCER:
            return "waitCER";
        case diametercomm::Peer::State::Closing:
            return "closing";
        case diametercomm::Peer::State::Closed:
        default:
            return reconnecting ? "reconnecting" : "closed";
    }
}

/**
 * Gauge value of a connection state (h2diagent_diameter_client_connection_state):
 * 0 closed, 1 open, 2 reconnecting, 3 capabilities exchange (waitCEA/waitCER),
 * 4 closing (DPR sent).
 */
inline int stateValue(const std::string& state) {
    if (state == "open") return 1;
    if (state == "reconnecting") return 2;
    if (state == "waitCEA" || state == "waitCER") return 3;
    if (state == "closing") return 4;
    return 0;
}

/** An endpoint text from diametercomm, empty when not connected. */
inline std::string endpointOrEmpty(const std::string& endpoint) {
    return (endpoint.empty() || endpoint[0] == '<') ? "" : endpoint;
}

/** Client leg connection (the peer address falls back to the configured one). */
inline ConnectionInfo clientInfo(const diametercomm::DiameterClient& client, int index) {
    ConnectionInfo info;
    info.leg = "client";
    info.index = index;
    info.transport = transportName(client.transport());
    info.state = stateName(client.state(), client.reconnecting());
    info.watchdog = client.watchdogMuted() ? "mute" : "answer";
    if (auto peer = client.peer()) {
        info.localAddress = endpointOrEmpty(peer->localEndpoint());
        info.peerAddress = endpointOrEmpty(peer->remoteEndpoint());
        if (info.state == "open" || info.state == "closing") {
            info.peerOriginHost = peer->remoteOriginHost();
            info.peerOriginRealm = peer->remoteOriginRealm();
        }
        if (client.transport() == diametercomm::Transport::SCTP && info.state != "closed" &&
            info.state != "reconnecting") {
            info.paths = peer->sctpPaths();
            info.localAddresses = peer->sctpLocalAddresses();
        }
    }
    if (info.peerAddress.empty() && !client.remoteHost().empty())
        info.peerAddress = client.remoteHost() + ":" + std::to_string(client.remotePort());
    return info;
}

/** Server leg connection (a peer connected to the gateway listener). */
inline ConnectionInfo serverInfo(const diametercomm::Peer& peer, int index) {
    ConnectionInfo info;
    info.leg = "server";
    info.index = index;
    info.transport = transportName(peer.transport());
    info.state = stateName(peer.state());
    info.localAddress = endpointOrEmpty(peer.localEndpoint());
    info.peerAddress = endpointOrEmpty(peer.remoteEndpoint());
    info.peerOriginHost = peer.remoteOriginHost();
    info.peerOriginRealm = peer.remoteOriginRealm();
    info.watchdog = peer.watchdogMuted() ? "mute" : "answer";
    if (peer.transport() == diametercomm::Transport::SCTP) {
        info.paths = peer.sctpPaths();
        info.localAddresses = peer.sctpLocalAddresses();
    }
    return info;
}

/** One connection as json (empty texts are omitted). */
inline nlohmann::json toJson(const ConnectionInfo& c) {
    nlohmann::json j = {{"leg", c.leg}, {"index", c.index}, {"transport", c.transport}, {"state", c.state}};
    if (!c.localAddress.empty()) j["localAddress"] = c.localAddress;
    if (!c.peerAddress.empty()) j["peerAddress"] = c.peerAddress;
    if (!c.peerOriginHost.empty()) j["peerOriginHost"] = c.peerOriginHost;
    if (!c.peerOriginRealm.empty()) j["peerOriginRealm"] = c.peerOriginRealm;
    if (!c.watchdog.empty()) j["watchdog"] = c.watchdog;
    if (!c.paths.empty()) {
        nlohmann::json paths = nlohmann::json::array();
        for (const auto& p : c.paths)
            paths.push_back({{"address", p.address}, {"state", p.state}, {"primary", p.primary}});
        j["paths"] = paths;
    }
    if (!c.localAddresses.empty()) j["localAddresses"] = c.localAddresses;
    return j;
}

inline nlohmann::json peersJson(const std::vector<ConnectionInfo>& connections) {
    nlohmann::json list = nlohmann::json::array();
    for (const auto& c : connections) list.push_back(toJson(c));
    return {{"connections", list}};
}

/**
 * Running configuration (no secrets: key passwords are never shown).
 *
 * @param dictionaries loaded dictionaries: file path and application id
 */
inline nlohmann::json configurationJson(const GatewayConfig& c,
                                        const std::vector<std::pair<std::string, uint32_t>>& dictionaries) {
    nlohmann::json dicts = nlohmann::json::array();
    for (const auto& [path, appId] : dictionaries) dicts.push_back({{"file", path}, {"applicationId", appId}});
    nlohmann::json decodeAs = nlohmann::json::object();
    for (const auto& [avp, form] : c.decodeAs) decodeAs[avp] = form;

    nlohmann::json diameter = {{"serverPort", c.diameterPort},
                               {"serverLocalHost", c.diameterServerLocalHost},
                               {"serverTransport", transportName(c.diameterServerTransport)},
                               {"serverTls", !c.diameterServerKeyFile.empty() && !c.diameterServerCrtFile.empty()},
                               {"serverClientVerify", !c.diameterServerCaFile.empty()},
                               {"originHost", c.originHost},
                               {"originRealm", c.originRealm},
                               {"productName", c.productName},
                               {"watchdogIntervalSec", c.watchdogIntervalSec},
                               {"watchdogMaxUnanswered", c.watchdogMaxUnanswered},
                               {"timeoutMs", c.diameterTimeoutMs},
                               {"dictionaries", dicts},
                               {"decodeAs", decodeAs}};
    // extra capabilities AVPs (--cer / --cea), as given
    if (!c.cerAvps.is_null()) diameter["cer"] = {{"file", c.cerFile}, {"avps", c.cerAvps}};
    if (!c.ceaAvps.is_null()) diameter["cea"] = {{"file", c.ceaFile}, {"avps", c.ceaAvps}};
    if (!c.diameterPeerHost.empty()) {
        diameter["peer"] = {{"host", c.diameterPeerHost},
                            {"port", c.diameterPeerPort},
                            {"transport", transportName(c.diameterClientTransport)},
                            {"connections", c.diameterConnections},
                            {"ioThreads", helpers::diameterIoThreads(c)},
                            {"localHost", c.diameterClientLocalHost.empty() ? "auto" : c.diameterClientLocalHost},
                            {"tls", c.secureDiameterClient}};
    }

    if (c.diameterServerTransport == diametercomm::Transport::SCTP ||
        c.diameterClientTransport == diametercomm::Transport::SCTP) {
        diameter["sctp"] = {{"heartbeatIntervalMs", c.sctp.heartbeatIntervalMs},
                            {"pathMaxRetrans", c.sctp.pathMaxRetrans},
                            {"primaryPeerAddress", c.sctp.primaryPeerAddress},
                            {"rtoInitialMs", c.sctp.rtoInitialMs},
                            {"rtoMinMs", c.sctp.rtoMinMs},
                            {"rtoMaxMs", c.sctp.rtoMaxMs},
                            {"assocMaxRetrans", c.sctp.assocMaxRetrans}};
    }
    diameter["ceaResultCode"] = c.ceaResultCode < 0 ? nlohmann::json("none") : nlohmann::json(c.ceaResultCode);
    return {{"diameter", diameter},
            {"h2agent", {{"host", c.h2agentHost}, {"port", c.h2agentPort}, {"connections", c.h2agentConnections}}},
            {"http2ServerPort", c.http2ServerPort},
            {"http2ServerThreads", helpers::http2ServerThreads(c)},
            {"adminPort", c.adminPort},
            {"metrics",
             {{"enabled", c.metricsEnabled},
              {"prometheusPort", c.prometheusPort},
              {"additionalLabels", c.metricsAdditionalLabelAvps}}},
            {"workers", c.workers}};
}

/** Admin answer. */
struct Response {
    int status{200};
    std::string body;
    std::string contentType{"application/json"};
};

/** Value of a query parameter ("a=1&level=Debug"), empty when absent. */
inline std::string queryValue(const std::string& query, const std::string& name) {
    std::size_t pos = 0;
    while (pos <= query.size()) {
        std::size_t end = query.find('&', pos);
        if (end == std::string::npos) end = query.size();
        const std::string pair = query.substr(pos, end - pos);
        const std::size_t eq = pair.find('=');
        if (pair.substr(0, eq) == name) return eq == std::string::npos ? "" : pair.substr(eq + 1);
        pos = end + 1;
    }
    return "";
}

inline Response jsonResponse(int status, const nlohmann::json& body) {
    return {status, body.dump(), "application/json"};
}

inline Response result(int status, bool ok, const std::string& response) {
    return jsonResponse(status, {{"result", ok ? "true" : "false"}, {"response", response}});
}

/** CEA Result-Code text: "none" (-1: no CEA) or an integer 1000..5999. */
inline bool parseCeaResultCode(const std::string& text, int32_t& code) {
    if (text == "none") {
        code = -1;
        return true;
    }
    if (text.empty() || text.size() > 4 || text.find_first_not_of("0123456789") != std::string::npos) return false;
    code = std::stoi(text);
    return code >= 1000 && code <= 5999;
}

/**
 * Parses PUT /admin/v1/peers/<leg>/<index> (tail "<leg>/<index>") and its query.
 * @return empty on success, else the error
 */
inline std::string parsePeerOperation(const std::string& tail, const std::string& query, PeerOperation& op) {
    const std::size_t slash = tail.find('/');
    if (slash == std::string::npos) return "expected /admin/v1/peers/<client|server>/<index>";
    op.leg = tail.substr(0, slash);
    const std::string index = tail.substr(slash + 1);
    if (op.leg != "client" && op.leg != "server") return "unknown leg '" + op.leg + "' (client, server)";
    if (index.empty() || index.size() > 6 || index.find_first_not_of("0123456789") != std::string::npos)
        return "invalid index '" + index + "'";
    op.index = std::stoi(index);
    op.watchdog = queryValue(query, "watchdog");
    op.action = queryValue(query, "action");
    if (op.watchdog.empty() == op.action.empty()) return "give one of 'watchdog' (mute|answer) or 'action'";
    if (!op.watchdog.empty() && op.watchdog != "mute" && op.watchdog != "answer")
        return "invalid watchdog '" + op.watchdog + "' (mute, answer)";
    if (!op.action.empty() && op.action != "close" && op.action != "dpr" && op.action != "connect")
        return "invalid action '" + op.action + "' (close, dpr, connect)";
    const std::string cause = queryValue(query, "cause");
    if (!cause.empty() && op.action != "dpr") return "'cause' only goes with action=dpr";
    if (!disconnectCause(cause, op.cause))
        return "invalid cause '" + cause + "' (REBOOTING, BUSY, DO_NOT_WANT_TO_TALK_TO_YOU)";
    if (op.action == "connect" && op.leg != "client") return "action=connect is for client connections";
    return "";
}

/**
 * Route an admin request.
 *
 * @param peers snapshot of the Diameter connections (called for GET peers only)
 * @param configuration running configuration (called for GET configuration only)
 */
inline Response handle(const std::string& method, const std::string& path, const std::string& query,
                       const std::function<std::vector<ConnectionInfo>()>& peers,
                       const std::function<nlohmann::json()>& configuration,
                       const std::function<Response(const PeerOperation&)>& peerOperation = nullptr,
                       const std::function<Response(int32_t ceaResultCode)>& setCeaResultCode = nullptr) {
    static const std::string prefix = "/admin/v1/";
    std::string resource = path.compare(0, prefix.size(), prefix) == 0 ? path.substr(prefix.size()) : "";
    while (!resource.empty() && resource.back() == '/') resource.pop_back();

    // fault injection
    if (resource.compare(0, 6, "peers/") == 0) {
        if (method != "PUT") return result(405, false, "method not allowed (PUT)");
        PeerOperation op;
        const std::string err = parsePeerOperation(resource.substr(6), query, op);
        if (!err.empty()) return result(400, false, err);
        return peerOperation ? peerOperation(op)
                             : result(404, false, "no connection " + op.leg + "/" + std::to_string(op.index));
    }
    if (resource == "configuration" && method == "PUT") {
        const std::string text = queryValue(query, "ceaResultCode");
        int32_t code = 0;
        if (!parseCeaResultCode(text, code))
            return result(400, false, "invalid ceaResultCode '" + text + "' (1000..5999 or none)");
        return setCeaResultCode ? setCeaResultCode(code) : result(404, false, "no Diameter server leg");
    }

    if (resource == "health" || resource == "peers" || resource == "configuration") {
        if (method != "GET")
            return result(405, false,
                          resource == "configuration" ? "method not allowed (GET, PUT)" : "method not allowed (GET)");
        if (resource == "health") return jsonResponse(200, {{"status", "healthy"}});
        if (resource == "peers") return jsonResponse(200, peersJson(peers ? peers() : std::vector<ConnectionInfo>{}));
        return jsonResponse(200, configuration ? configuration() : nlohmann::json::object());
    }
    if (resource == "logging") {
        if (method == "GET")
            return {200, ert::tracing::Logger::levelAsString(ert::tracing::Logger::getLevel()), "text/plain"};
        if (method != "PUT") return result(405, false, "method not allowed (GET, PUT)");
        const std::string level = queryValue(query, "level");
        const std::string previous = ert::tracing::Logger::levelAsString(ert::tracing::Logger::getLevel());
        if (level.empty() || !ert::tracing::Logger::setLevel(level))
            return result(400, false, "invalid level '" + level + "' (Debug|Informational|Notice|Warning|Error|...)");
        if (level != previous) {
            ert::tracing::Logger::warning(
                ert::tracing::Logger::asString("Log level changed: %s -> %s", previous.c_str(), level.c_str()),
                ERT_FILE_LOCATION);
        }
        return result(200, true, "log level: " + level);
    }
    return result(404, false, "unknown resource '" + path + "'");
}

}  // namespace admin
}  // namespace h2diagent
}  // namespace ert
