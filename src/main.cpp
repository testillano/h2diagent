/*
C++ HTTP/2 - DIAMETER Gateway Service (translation agent)
https://github.com/testillano/h2diagent
Licensed under the MIT License. Copyright (c) 2024 Eduardo Ramos
*/

#include <getopt.h>

#include <boost/asio.hpp>
#include <csignal>
#include <cstring>
#include <ert/h2diagent/Admin.hpp>
#include <ert/h2diagent/DecodeAs.hpp>
#include <ert/h2diagent/Gateway.hpp>
#include <ert/h2diagent/helpers.hpp>
#include <ert/tracing/Logger.hpp>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

const char* progname = "h2diagent";
const char* version = "0.0.1";

namespace {

void printBanner() {
    std::cout << R"(
 _     ____     _ _
| |__ |___ \ __| (_) __ _  __ _  ___ _ __ | |_
| '_ \  __) / _` | |/ _` |/ _` |/ _ \ '_ \| __|
| | | |/ __/ (_| | | (_| | (_| |  __/ | | | |_
|_| |_|_____\__,_|_|\__,_|\__, |\___|_| |_|\__|
                           |___/

https://github.com/testillano/h2diagent

)" << std::endl;
}

// Convert a validated transport token ("tcp"/"sctp") to diametercomm::Transport.
// Validation/normalization is done by helpers::normalizeTransport (unit-tested).
ert::diametercomm::Transport toTransport(const std::string& normalized) {
    return normalized == "sctp" ? ert::diametercomm::Transport::SCTP : ert::diametercomm::Transport::TCP;
}

const char* transportName(ert::diametercomm::Transport t) {
    return t == ert::diametercomm::Transport::SCTP ? "sctp" : "tcp";
}

void usage(const char* name) {
    std::cout
        << name << " - C++ HTTP/2 - DIAMETER Gateway Service (translation agent)\n\n"
        << "Usage: " << name << " [options]\n\n"
        << "Options:\n\n"
        << "Diameter:\n"
        << "  --diameter-port <port>          Diameter listen port (default: 3868)\n"
        << "  --diameter-peer-host <host>     Remote Diameter peer host (for outbound)\n"
        << "  --diameter-peer-port <port>     Remote Diameter peer port (default: 3868)\n"
        << "  --origin-host <identity>        Origin-Host for CER (default: hostname)\n"
        << "  --origin-realm <realm>          Origin-Realm for CER\n"
        << "  --product-name <name>           Product-Name for CER (default: h2diagent)\n"
        << "  --dictionary <path>             Diameter dictionary JSON file (repeatable for multi-stack)\n"
        << "  --watchdog-interval <seconds>   DWR interval (default: 30)\n"
        << "  --watchdog-max-unanswered <n>   Client connections: close (and reconnect) after n\n"
        << "                                  consecutive DWRs with nothing received from the peer\n"
        << "                                  (RFC 3539 failure detection; about (n+1) x interval).\n"
        << "                                  0 = never close, keepalive only (default: 2)\n"
        << "  --diameter-timeout-ms <ms>      Transaction timeout in milliseconds (default: 5000)\n"
        << "  --diameter-server-transport <tcp|sctp>  Inbound Diameter server (listener) transport\n"
        << "                                  (default: tcp)\n"
        << "  --diameter-client-transport <tcp|sctp>  Outbound Diameter client (to peer) transport\n"
        << "                                  (default: tcp)\n"
        << "  --diameter-server-local-host <ip[,ip...]>  Listener address(es) (default: 0.0.0.0; IPv4 or\n"
        << "                                  IPv6). A list (same family) is an SCTP multihomed listener.\n"
        << "  --diameter-connections <N>      Number of outbound Diameter client connections to the\n"
        << "                                  peer (default: 1). N>1 opens a round-robin pool for\n"
        << "                                  robustness/headroom. TCP only: with sctp, N>1 fails fast\n"
        << "                                  (SCTP uses a single association; multi-streaming not\n"
        << "                                  implemented). The peer must accept N connections per\n"
        << "                                  origin-host.\n"
        << "  --diameter-io-threads <n>       Threads of those connections, each with its own\n"
        << "                                  io_context; the connections are spread over them\n"
        << "                                  round-robin (default: one per connection, up to\n"
        << "                                  --workers).\n\n"
        << "  --diameter-client-local-host <ip>  Local source address to bind the outbound Diameter\n"
        << "                                  client to. For SCTP this single-homes the association so\n"
        << "                                  the INIT advertises ONLY this address (avoids non-routable\n"
        << "                                  local interfaces, e.g. docker0, that stall the handshake in\n"
        << "                                  COOKIE_WAIT). Default: auto-derive the egress source toward\n"
        << "                                  the peer. Harmless for TCP (pins the egress source).\n"
        << "                                  SCTP: a comma separated list multihomes the association\n"
        << "                                  (every address bound and advertised).\n"
        << "                                  --diameter-peer-host may also be a list of addresses over\n"
        << "                                  SCTP (several peer paths).\n\n"
        << "SCTP (multihoming path supervision; kernel defaults when not given):\n"
        << "  --sctp-heartbeat-interval-ms <ms>  Path heartbeat interval.\n"
        << "  --sctp-path-max-retrans <n>     Retransmissions before a path is inactive.\n"
        << "  --sctp-primary-peer-address <ip>  Peer address to use as primary path (client).\n"
        << "  --sctp-rto-initial-ms <ms>      Initial retransmission timeout (RTO).\n"
        << "  --sctp-rto-min-ms <ms>          Minimum RTO (the kernel refuses too low values).\n"
        << "  --sctp-rto-max-ms <ms>          Maximum RTO: retransmissions double the RTO up to it.\n"
        << "  --sctp-assoc-max-retrans <n>    Retransmissions of the whole association before it\n"
        << "                                  is aborted. With the RTO it bounds how long a dead\n"
        << "                                  association lives (kernel defaults: minutes).\n\n"
        << "Diameter TLS (TCP only; SCTP/DTLS not supported -- see README):\n"
        << "  --diameter-server-key <path>    Server private key (PEM) to enable inbound TLS.\n"
        << "  --diameter-server-crt <path>    Server certificate (PEM) to enable inbound TLS.\n"
        << "                                  Both key and crt must be provided to secure the server.\n"
        << "  --diameter-server-key-password <pass>  Password for the server key (optional).\n"
        << "  --diameter-server-ca <path>     CA (PEM) to require and verify the client certificate\n"
        << "                                  (mutual TLS); needs the server key and crt (optional).\n"
        << "  --secure-diameter-client        Enable TLS on the outbound Diameter client.\n"
        << "  --diameter-client-ca <path>     CA (PEM) to verify the remote server cert (optional).\n"
        << "  --diameter-client-crt <path>    Client certificate (PEM) for mutual TLS (optional).\n"
        << "  --diameter-client-key <path>    Client private key (PEM) for mutual TLS (optional).\n"
        << "  --diameter-client-key-password <pass>  Password for the client key (optional).\n\n"
        << "HTTP/2 (towards h2agent):\n"
        << "  --h2agent-host <host>           h2agent traffic server host (default: localhost)\n"
        << "  --h2agent-port <port>           h2agent traffic server port (default: 8000)\n"
        << "  --h2agent-connections <n>       HTTP/2 connections to h2agent for the inbound requests,\n"
        << "                                  each with its own thread, round-robin (default: 4)\n\n"
        << "HTTP/2 (for outbound from h2agent):\n"
        << "  --http2-server-port <port>      HTTP/2 listen port for h2agent client (default: 8005).\n"
        << "                                  Without --diameter-peer-host, its requests (e.g. RAR)\n"
        << "                                  go on the server leg, to the peer named by Destination-Host.\n"
        << "  --http2-server-threads <n>      Threads of that HTTP/2 server (default: --workers)\n\n"
        << "General:\n"
        << "  --workers <n>                   Worker threads (default: nproc)\n"
        << "  [-l|--log-level <level>]        Log level: Debug|Informational|Notice|Warning|Error (default: Warning)\n"
        << "  [-v|--verbose]                  Output log traces on console\n"
        << "  --admin-port <port>             Admin interface (/admin/v1) port (default: 8079); 0 disables it\n"
        << "  --prometheus-port <port>        Prometheus scrape port (default: 8085)\n"
        << "  --disable-metrics               Disable prometheus metrics\n\n"
        << "  --metrics-additional-label <AVP>  Add an extra label to the Diameter CLIENT metrics,\n"
        << "                                  valued from this AVP (by name) of each outbound request\n"
        << "                                  (e.g. CC-Request-Type). Repeatable for several labels.\n"
        << "                                  Use LOW-cardinality AVPs only. (application_id is always\n"
        << "                                  present, taken from the message header.)\n\n"
        << "  --decode-as <AVP>=<form>        Decode this OctetString AVP (by name) towards h2agent in a\n"
        << "                                  readable form instead of hex: {\"<form>\": ...}, or\n"
        << "                                  {\"hex\": ...} when its bytes do not fit. Forms: text|ipv4|\n"
        << "                                  ipv6|ipv6Prefix|msTimeZone|uli (the readable forms accepted\n"
        << "                                  outbound). Repeatable. Default: hex for every OctetString.\n\n"
        << "  --cer <file>                    Json file with extra AVPs for the CER sent to the peer\n"
        << "                                  (gateway AVP mapping, e.g. {\"Supported-Vendor-Id\": 10415}).\n"
        << "                                  The AVPs built from the options win: an equal one is\n"
        << "                                  ignored, a different one is a start-up error.\n"
        << "  --cea <file>                    Same, for the CEA answered to the peers (server leg).\n"
        << "  --cea-result-code <code|none>   Result-Code of the CEA answered (server leg; default 2001).\n"
        << "                                  Another code rejects the capabilities exchange (e.g. 5010)\n"
        << "                                  and closes; 'none' answers no CEA. Negative tests (also\n"
        << "                                  PUT /admin/v1/configuration?ceaResultCode=).\n\n"
        << "  [-V|--version]                  Program version\n"
        << "  [-h|--help]                     This help\n"
        << std::endl;
}

}  // anonymous namespace

// Global for signal handler
static boost::asio::io_context* g_io = nullptr;

void signalHandler(int signum) {
    std::cerr << "\nSignal received: " << signum << std::endl;
    if (g_io) g_io->stop();
}

int main(int argc, char* argv[]) {
    // Line-buffered stdout for real-time Docker logs
    setlinebuf(stdout);

    ert::h2diagent::GatewayConfig config;
    bool verbose = false;
    std::string logLevel = "Warning";

    // Default origin-host to hostname
    char hostname[256];
    gethostname(hostname, sizeof(hostname));
    config.originHost = hostname;

    static struct option long_options[] = {
        {"diameter-port", required_argument, nullptr, 0},
        {"diameter-peer-host", required_argument, nullptr, 0},
        {"diameter-peer-port", required_argument, nullptr, 0},
        {"origin-host", required_argument, nullptr, 0},
        {"origin-realm", required_argument, nullptr, 0},
        {"product-name", required_argument, nullptr, 0},
        {"dictionary", required_argument, nullptr, 0},
        {"watchdog-interval", required_argument, nullptr, 0},
        {"diameter-timeout-ms", required_argument, nullptr, 0},
        {"diameter-server-transport", required_argument, nullptr, 0},
        {"diameter-client-transport", required_argument, nullptr, 0},
        {"diameter-connections", required_argument, nullptr, 0},
        {"diameter-io-threads", required_argument, nullptr, 0},
        {"diameter-client-local-host", required_argument, nullptr, 0},
        {"diameter-server-local-host", required_argument, nullptr, 0},
        {"sctp-heartbeat-interval-ms", required_argument, nullptr, 0},
        {"sctp-path-max-retrans", required_argument, nullptr, 0},
        {"sctp-primary-peer-address", required_argument, nullptr, 0},
        {"sctp-rto-initial-ms", required_argument, nullptr, 0},
        {"sctp-rto-min-ms", required_argument, nullptr, 0},
        {"sctp-rto-max-ms", required_argument, nullptr, 0},
        {"sctp-assoc-max-retrans", required_argument, nullptr, 0},
        {"watchdog-max-unanswered", required_argument, nullptr, 0},
        {"diameter-server-key", required_argument, nullptr, 0},
        {"diameter-server-crt", required_argument, nullptr, 0},
        {"diameter-server-key-password", required_argument, nullptr, 0},
        {"diameter-server-ca", required_argument, nullptr, 0},
        {"secure-diameter-client", no_argument, nullptr, 0},
        {"diameter-client-ca", required_argument, nullptr, 0},
        {"diameter-client-crt", required_argument, nullptr, 0},
        {"diameter-client-key", required_argument, nullptr, 0},
        {"diameter-client-key-password", required_argument, nullptr, 0},
        {"h2agent-host", required_argument, nullptr, 0},
        {"h2agent-port", required_argument, nullptr, 0},
        {"h2agent-connections", required_argument, nullptr, 0},
        {"http2-server-port", required_argument, nullptr, 0},
        {"workers", required_argument, nullptr, 0},
        {"http2-server-threads", required_argument, nullptr, 0},
        {"log-level", required_argument, nullptr, 'l'},
        {"verbose", no_argument, nullptr, 'v'},
        {"admin-port", required_argument, nullptr, 0},
        {"prometheus-port", required_argument, nullptr, 0},
        {"disable-metrics", no_argument, nullptr, 0},
        {"metrics-additional-label", required_argument, nullptr, 0},
        {"decode-as", required_argument, nullptr, 0},
        {"cer", required_argument, nullptr, 0},
        {"cea", required_argument, nullptr, 0},
        {"cea-result-code", required_argument, nullptr, 0},
        {"version", no_argument, nullptr, 'V'},
        {"help", no_argument, nullptr, 'h'},
        {nullptr, 0, nullptr, 0},
    };

    int opt;
    int option_index = 0;
    while ((opt = getopt_long(argc, argv, "l:vVh", long_options, &option_index)) != -1) {
        switch (opt) {
            case 0: {
                std::string name(long_options[option_index].name);
                if (name == "diameter-port")
                    config.diameterPort = std::stoi(optarg);
                else if (name == "diameter-peer-host")
                    config.diameterPeerHost = optarg;
                else if (name == "diameter-peer-port")
                    config.diameterPeerPort = std::stoi(optarg);
                else if (name == "origin-host")
                    config.originHost = optarg;
                else if (name == "origin-realm")
                    config.originRealm = optarg;
                else if (name == "product-name")
                    config.productName = optarg;
                else if (name == "dictionary")
                    config.dictionaryPaths.push_back(optarg);
                else if (name == "watchdog-interval")
                    config.watchdogIntervalSec = std::stoi(optarg);
                else if (name == "watchdog-max-unanswered")
                    config.watchdogMaxUnanswered = std::stoul(optarg);
                else if (name == "diameter-timeout-ms")
                    config.diameterTimeoutMs = std::stoi(optarg);
                else if (name == "diameter-server-transport") {
                    std::string norm;
                    if (!ert::h2diagent::helpers::normalizeTransport(optarg, norm)) {
                        std::cerr << "Invalid --diameter-server-transport value '" << optarg << "' (expected tcp|sctp)"
                                  << std::endl;
                        return 1;
                    }
                    config.diameterServerTransport = toTransport(norm);
                } else if (name == "diameter-client-transport") {
                    std::string norm;
                    if (!ert::h2diagent::helpers::normalizeTransport(optarg, norm)) {
                        std::cerr << "Invalid --diameter-client-transport value '" << optarg << "' (expected tcp|sctp)"
                                  << std::endl;
                        return 1;
                    }
                    config.diameterClientTransport = toTransport(norm);
                } else if (name == "diameter-connections") {
                    config.diameterConnections = std::stoi(optarg);
                } else if (name == "diameter-io-threads") {
                    config.diameterIoThreads = std::stoi(optarg);
                    if (config.diameterIoThreads < 1) {
                        std::cerr << "Invalid --diameter-io-threads: must be >= 1" << std::endl;
                        return 1;
                    }
                } else if (name == "diameter-server-local-host") {
                    config.diameterServerLocalHost = optarg;
                } else if (name == "sctp-heartbeat-interval-ms") {
                    config.sctp.heartbeatIntervalMs = std::stoul(optarg);
                } else if (name == "sctp-path-max-retrans") {
                    config.sctp.pathMaxRetrans = static_cast<uint16_t>(std::stoul(optarg));
                } else if (name == "sctp-primary-peer-address") {
                    config.sctp.primaryPeerAddress = optarg;
                } else if (name == "sctp-rto-initial-ms") {
                    config.sctp.rtoInitialMs = std::stoul(optarg);
                } else if (name == "sctp-rto-min-ms") {
                    config.sctp.rtoMinMs = std::stoul(optarg);
                } else if (name == "sctp-rto-max-ms") {
                    config.sctp.rtoMaxMs = std::stoul(optarg);
                } else if (name == "sctp-assoc-max-retrans") {
                    config.sctp.assocMaxRetrans = static_cast<uint16_t>(std::stoul(optarg));
                } else if (name == "diameter-client-local-host") {
                    config.diameterClientLocalHost = optarg;
                } else if (name == "diameter-server-key")
                    config.diameterServerKeyFile = optarg;
                else if (name == "diameter-server-crt")
                    config.diameterServerCrtFile = optarg;
                else if (name == "diameter-server-key-password")
                    config.diameterServerKeyPassword = optarg;
                else if (name == "diameter-server-ca")
                    config.diameterServerCaFile = optarg;
                else if (name == "secure-diameter-client")
                    config.secureDiameterClient = true;
                else if (name == "diameter-client-ca")
                    config.diameterClientCaFile = optarg;
                else if (name == "diameter-client-crt")
                    config.diameterClientCrtFile = optarg;
                else if (name == "diameter-client-key")
                    config.diameterClientKeyFile = optarg;
                else if (name == "diameter-client-key-password")
                    config.diameterClientKeyPassword = optarg;
                else if (name == "h2agent-host")
                    config.h2agentHost = optarg;
                else if (name == "h2agent-port")
                    config.h2agentPort = std::stoi(optarg);
                else if (name == "h2agent-connections") {
                    config.h2agentConnections = std::stoi(optarg);
                    if (config.h2agentConnections < 1) {
                        std::cerr << "Invalid --h2agent-connections: must be >= 1" << std::endl;
                        return 1;
                    }
                } else if (name == "http2-server-port")
                    config.http2ServerPort = std::stoi(optarg);
                else if (name == "workers")
                    config.workers = std::stoi(optarg);
                else if (name == "http2-server-threads") {
                    config.http2ServerThreads = std::stoi(optarg);
                    if (config.http2ServerThreads < 1) {
                        std::cerr << "Invalid --http2-server-threads: must be >= 1" << std::endl;
                        return 1;
                    }
                } else if (name == "admin-port")
                    config.adminPort = std::stoi(optarg);
                else if (name == "prometheus-port")
                    config.prometheusPort = std::stoi(optarg);
                else if (name == "disable-metrics")
                    config.metricsEnabled = false;
                else if (name == "metrics-additional-label")
                    config.metricsAdditionalLabelAvps.push_back(optarg);
                else if (name == "decode-as") {
                    ert::h2diagent::helpers::DecodeAsEntry entry;
                    std::string err;
                    if (!ert::h2diagent::helpers::parseDecodeAs(optarg, entry, err)) {
                        std::cerr << "Invalid --decode-as: " << err << std::endl;
                        return 1;
                    }
                    config.decodeAs.push_back(entry);
                } else if (name == "cea-result-code") {
                    if (!ert::h2diagent::admin::parseCeaResultCode(optarg, config.ceaResultCode)) {
                        std::cerr << "Invalid --cea-result-code '" << optarg << "' (1000..5999 or none)" << std::endl;
                        return 1;
                    }
                } else if (name == "cer" || name == "cea") {
                    std::ifstream ifs(optarg);
                    nlohmann::json j;
                    try {
                        if (!ifs.is_open()) throw std::runtime_error("cannot read the file");
                        j = nlohmann::json::parse(ifs);
                    } catch (const std::exception& e) {
                        std::cerr << "Invalid --" << name << " '" << optarg << "': " << e.what() << std::endl;
                        return 1;
                    }
                    if (name == "cer") {
                        config.cerFile = optarg;
                        config.cerAvps = std::move(j);
                    } else {
                        config.ceaFile = optarg;
                        config.ceaAvps = std::move(j);
                    }
                }
                break;
            }
            case 'l':
                logLevel = optarg;
                break;
            case 'v':
                verbose = true;
                break;
            case 'V':
                std::cout << progname << " " << version << std::endl;
                return 0;
            case 'h':
                usage(progname);
                return 0;
            default:
                usage(progname);
                return 1;
        }
    }

    // Initialize logger
    ert::tracing::Logger::initialize(progname);
    ert::tracing::Logger::verbose(verbose);

    if (logLevel == "Debug")
        ert::tracing::Logger::setLevel(ert::tracing::Logger::Debug);
    else if (logLevel == "Informational")
        ert::tracing::Logger::setLevel(ert::tracing::Logger::Informational);
    else if (logLevel == "Notice")
        ert::tracing::Logger::setLevel(ert::tracing::Logger::Notice);
    else if (logLevel == "Warning")
        ert::tracing::Logger::setLevel(ert::tracing::Logger::Warning);
    else if (logLevel == "Error")
        ert::tracing::Logger::setLevel(ert::tracing::Logger::Error);

    printBanner();

    // Fail fast on invalid --diameter-connections (only meaningful when an
    // outbound client is configured). N>=1; N>1 is TCP only (SCTP + N>1 rejected).
    if (!config.diameterPeerHost.empty()) {
        std::string connErr;
        if (!ert::h2diagent::helpers::validateDiameterConnections(
                config.diameterConnections, config.diameterClientTransport == ert::diametercomm::Transport::SCTP,
                connErr)) {
            std::cerr << "Invalid --diameter-connections: " << connErr << std::endl;
            return 1;
        }
    }

    // Server client verification (mTLS) needs a TLS server
    {
        std::string caErr;
        if (!ert::h2diagent::helpers::validateServerClientCa(config.diameterServerCaFile, config.diameterServerKeyFile,
                                                             config.diameterServerCrtFile, caErr)) {
            std::cerr << "Invalid option: " << caErr << std::endl;
            return 1;
        }
    }

    // SCTP RTO bounds: fail fast with the reason (the kernel would only say EINVAL)
    {
        const std::string sctpErr = ert::diametercomm::sctp::validateOptions(config.sctp);
        if (!sctpErr.empty()) {
            std::cerr << "Invalid SCTP options: " << sctpErr << std::endl;
            return 1;
        }
    }

    // Multihoming lists: SCTP only, addresses of one family
    {
        const bool clientSctp = config.diameterClientTransport == ert::diametercomm::Transport::SCTP;
        const bool serverSctp = config.diameterServerTransport == ert::diametercomm::Transport::SCTP;
        std::string addrErr;
        if (!ert::h2diagent::helpers::validateAddressOption("--diameter-peer-host", config.diameterPeerHost, clientSctp,
                                                            addrErr) ||
            !ert::h2diagent::helpers::validateAddressOption("--diameter-client-local-host",
                                                            config.diameterClientLocalHost, clientSctp, addrErr) ||
            !ert::h2diagent::helpers::validateAddressOption("--diameter-server-local-host",
                                                            config.diameterServerLocalHost, serverSctp, addrErr)) {
            std::cerr << "Invalid option: " << addrErr << std::endl;
            return 1;
        }
    }

    std::cout << "Starting " << progname << std::endl;
    std::cout << "Log level: " << logLevel << std::endl;
    std::cout << "Verbose (stdout): " << (verbose ? "true" : "false") << std::endl;
    std::cout << "Diameter listen port: " << config.diameterPort << std::endl;
    if (config.diameterPort > 0) {
        std::cout << "Diameter server transport: " << transportName(config.diameterServerTransport) << std::endl;
        std::cout << "Diameter server local host: " << config.diameterServerLocalHost << std::endl;
    }
    if (!config.diameterPeerHost.empty()) {
        std::cout << "Diameter peer: " << config.diameterPeerHost << ":" << config.diameterPeerPort << std::endl;
        std::cout << "Diameter client transport: " << transportName(config.diameterClientTransport) << std::endl;
        std::cout << "Diameter client connections: " << config.diameterConnections << " ("
                  << ert::h2diagent::helpers::diameterIoThreads(config) << " threads)" << std::endl;
        if (config.diameterClientTransport == ert::diametercomm::Transport::SCTP &&
            (config.sctp.heartbeatIntervalMs || config.sctp.pathMaxRetrans || !config.sctp.primaryPeerAddress.empty() ||
             config.sctp.rtoInitialMs || config.sctp.rtoMinMs || config.sctp.rtoMaxMs || config.sctp.assocMaxRetrans))
            std::cout << "SCTP heartbeat interval (ms): " << config.sctp.heartbeatIntervalMs
                      << ", path max retrans: " << config.sctp.pathMaxRetrans
                      << ", primary peer address: " << config.sctp.primaryPeerAddress
                      << ", rto initial/min/max (ms): " << config.sctp.rtoInitialMs << "/" << config.sctp.rtoMinMs
                      << "/" << config.sctp.rtoMaxMs << ", assoc max retrans: " << config.sctp.assocMaxRetrans
                      << " (0 = kernel default)" << std::endl;
        std::cout << "Diameter client watchdog: " << config.watchdogIntervalSec << " s, closes after "
                  << config.watchdogMaxUnanswered << " unanswered DWR (0 = never)" << std::endl;
        std::cout << "Diameter client local host: "
                  << (config.diameterClientLocalHost.empty() ? "auto" : config.diameterClientLocalHost) << std::endl;
    }
    std::cout << "Origin-Host: " << config.originHost << std::endl;
    std::cout << "Origin-Realm: " << config.originRealm << std::endl;
    std::cout << "Dictionary: ";
    if (config.dictionaryPaths.empty()) {
        std::cout << "<not provided>" << std::endl;
    } else {
        std::cout << std::endl;
        for (const auto& p : config.dictionaryPaths) std::cout << "  " << p << std::endl;
    }
    std::cout << "H2agent: " << config.h2agentHost << ":" << config.h2agentPort << " (" << config.h2agentConnections
              << " connections)" << std::endl;
    std::cout << "HTTP/2 server port (outbound): " << config.http2ServerPort << " ("
              << ert::h2diagent::helpers::http2ServerThreads(config) << " threads)" << std::endl;
    std::cout << "Admin port: " << (config.adminPort > 0 ? std::to_string(config.adminPort) : "disabled") << std::endl;
    if (config.ceaResultCode != 2001)
        std::cout << "CEA Result-Code: " << (config.ceaResultCode < 0 ? "none" : std::to_string(config.ceaResultCode))
                  << std::endl;
    if (!config.cerFile.empty()) std::cout << "CER extra AVPs: " << config.cerFile << std::endl;
    if (!config.ceaFile.empty()) std::cout << "CEA extra AVPs: " << config.ceaFile << std::endl;
    std::cout << "Prometheus port: " << (config.metricsEnabled ? std::to_string(config.prometheusPort) : "disabled")
              << std::endl;
    std::cout << std::endl;

    // Workers
    int workers = config.workers > 0 ? config.workers : std::thread::hardware_concurrency();

    // io_context
    boost::asio::io_context io(workers);
    g_io = &io;

    // Keep io_context alive (HTTP/2 server uses its own threads via nghttp2)
    auto work_guard = boost::asio::make_work_guard(io);

    // Signal handling
    std::signal(SIGTERM, signalHandler);
    std::signal(SIGINT, signalHandler);

    // Create and start gateway
    ert::h2diagent::Gateway gateway(io, config);
    try {
        gateway.start();
    } catch (const std::runtime_error& e) {  // invalid configuration found at start (e.g. --decode-as)
        std::cerr << e.what() << std::endl;
        return 1;
    }

    // Run io_context with worker threads
    std::vector<std::thread> threads;
    for (int i = 1; i < workers; ++i) {
        threads.emplace_back([&io]() { io.run(); });
    }
    io.run();  // main thread also runs

    // Wait for threads
    for (auto& t : threads) {
        if (t.joinable()) t.join();
    }

    gateway.stop();

    std::cout << "\n" << progname << " terminated." << std::endl;
    return 0;
}
