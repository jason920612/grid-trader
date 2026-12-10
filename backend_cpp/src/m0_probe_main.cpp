// gridtrader_m0_probe - M0 runtime probe for the GridTrader route C backend.
//
//   --self-test          SQLite WAL, Mbed TLS HMAC/PBKDF2, Asio strand/timer, llhttp, json, expected, zlib, curl
//   --live-http          4 real HTTPS endpoints via libcurl + Mbed TLS (no credentials involved)
//   --ca-bundle PATH     PEM CA bundle for --live-http (Linux default /etc/ssl/certs/ca-certificates.crt)
//   --work-dir DIR       scratch directory for the SQLite check (default: system temp dir)
//   --json               additionally print a machine-readable JSON summary as the last line
//   --version            print component versions
// Exit code: 0 all checks passed, 1 at least one failure, 2 usage error.
#include "core/m0_selfcheck.hpp"
#include "core/version.hpp"

#include <cstdint>
#include <exception>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace {

struct Options {
    bool self_test{false};
    bool live_http{false};
    bool version{false};
    bool json{false};
    bool help{false};
    std::string ca_bundle;
    std::filesystem::path work_dir;
};

void print_usage(std::ostream& os) {
    os << "usage: gridtrader_m0_probe [--self-test] [--live-http] [--ca-bundle PATH] [--work-dir DIR] [--json]"
          " [--version]\n";
}

bool parse_args(int argc, char** argv, Options& opt, std::string& error) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        auto need_value = [&](std::string& out) {
            if (i + 1 >= argc) {
                error = std::string(a) + " requires a value";
                return false;
            }
            out = argv[++i];
            return true;
        };
        if (a == "--self-test") opt.self_test = true;
        else if (a == "--live-http") opt.live_http = true;
        else if (a == "--version") opt.version = true;
        else if (a == "--json") opt.json = true;
        else if (a == "--help" || a == "-h") opt.help = true;
        else if (a == "--ca-bundle") {
            if (!need_value(opt.ca_bundle)) return false;
        } else if (a == "--work-dir") {
            std::string dir;
            if (!need_value(dir)) return false;
            opt.work_dir = dir;
        } else {
            error = "unknown argument: " + std::string(a);
            return false;
        }
    }
    return true;
}

int run(int argc, char** argv) {
    Options opt;
    std::string error;
    if (!parse_args(argc, argv, opt, error)) {
        std::cerr << "gridtrader_m0_probe: " << error << "\n";
        print_usage(std::cerr);
        return 2;
    }
    if (opt.help) {
        print_usage(std::cout);
        return 0;
    }
    if (!opt.self_test && !opt.live_http && !opt.version) {
        print_usage(std::cerr);
        return 2;
    }

    namespace m0 = gt::m0;
    std::cout << "== " << gt::core::kProductName << " - gridtrader_m0_probe " << gt::core::kVersion << " ("
              << gt::core::kMilestone << ")\n";
    nlohmann::json summary = {{"version", std::string(gt::core::kVersion)}};
    for (const auto& [component, version] : m0::dependency_versions()) {
        std::cout << "   " << std::left << std::setw(14) << component << version << "\n";
        summary["components"][component] = version;
    }

    m0::CurlGlobal curl_global;
    if (!curl_global.ok()) {
        std::cerr << "gridtrader_m0_probe: curl_global_init failed\n";
        return 1;
    }

    int failures = 0;
    if (opt.self_test) {
        std::cout << "\n== self-test\n";
        for (const auto& r : m0::run_self_test(m0::SelfTestOptions{opt.work_dir})) {
            std::cout << (r.ok ? "[ OK ] " : "[FAIL] ") << std::left << std::setw(18) << r.name << std::right
                      << std::setw(14) << m0::format_us(r.elapsed_us) << "  " << r.detail << "\n";
            if (!r.ok) ++failures;
            summary["self_test"].push_back(
                {{"name", r.name}, {"ok", r.ok}, {"elapsed_us", r.elapsed_us}, {"detail", r.detail}});
        }
    }

    if (opt.live_http) {
        m0::LiveHttpOptions live;
        live.ca_bundle = opt.ca_bundle.empty() ? m0::default_ca_bundle_path() : opt.ca_bundle;
        std::cout << "\n== live-http (libcurl + Mbed TLS, CA bundle: "
                  << (live.ca_bundle.empty() ? std::string("<none: pass --ca-bundle>") : live.ca_bundle) << ")\n";
        for (const auto& target : m0::default_https_targets()) {
            const m0::HttpsResult r = m0::probe_https(target, live);
            std::cout << (r.ok ? "[ OK ] " : "[FAIL] ") << std::left << std::setw(14) << r.name << std::right
                      << " HTTP " << r.http_status << "  total " << m0::format_us(r.total_us) << " (dns "
                      << m0::format_us(r.dns_us) << ", tcp " << m0::format_us(r.connect_us) << ", tls "
                      << m0::format_us(r.tls_us) << ", ttfb " << m0::format_us(r.first_byte_us) << ")\n"
                      << "       " << (r.tls_version.empty() ? "tls=?" : r.tls_version) << " "
                      << (r.tls_cipher.empty() ? "" : r.tls_cipher) << "  encoding="
                      << (r.content_encoding.empty() ? "identity" : r.content_encoding) << " wire=" << r.wire_bytes
                      << "B body=" << r.body_bytes << "B\n"
                      << "       " << (r.ok ? r.detail : r.error) << "\n";
            if (!r.ok) ++failures;
            summary["live_http"].push_back({{"name", r.name},
                                            {"url", r.url},
                                            {"ok", r.ok},
                                            {"http_status", r.http_status},
                                            {"total_us", r.total_us},
                                            {"tls_us", r.tls_us},
                                            {"tls_version", r.tls_version},
                                            {"tls_cipher", r.tls_cipher},
                                            {"content_encoding", r.content_encoding},
                                            {"wire_bytes", r.wire_bytes},
                                            {"body_bytes", r.body_bytes},
                                            {"detail", r.ok ? r.detail : r.error}});
        }
    }

    const m0::ProcessStats ps = m0::read_process_stats();
    std::cout << "\n== process (" << (ps.source.empty() ? "n/a" : ps.source) << ")\n";
    if (ps.available) {
        std::cout << "   VmRSS=" << ps.rss_kb << " kB  VmHWM=" << ps.peak_rss_kb << " kB  Threads=" << ps.threads << "\n";
        summary["process"] = {{"vm_rss_kb", ps.rss_kb}, {"vm_hwm_kb", ps.peak_rss_kb}, {"threads", ps.threads}};
    } else {
        std::cout << "   unavailable on this platform\n";
    }

    std::cout << "\n== result: " << (failures == 0 ? "ALL PASSED" : std::to_string(failures) + " FAILURE(S)") << "\n";
    summary["failures"] = failures;
    if (opt.json) std::cout << summary.dump() << "\n";
    std::cout.flush();
    return failures == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        return run(argc, argv);
    } catch (const std::exception& e) {
        std::cerr << "gridtrader_m0_probe: fatal: " << e.what() << "\n";
    } catch (...) {
        std::cerr << "gridtrader_m0_probe: fatal: unknown exception\n";
    }
    return 1;
}
