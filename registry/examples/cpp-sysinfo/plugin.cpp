#include "ark_native_plugin.hpp"
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

namespace {

std::string jsonEscape(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 8);
    for (unsigned char c : in) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:   out += static_cast<char>(c); break;
        }
    }
    return out;
}

std::string hostPlatform() {
#if defined(_WIN32)
    std::string os = "windows";
#elif defined(__APPLE__)
    std::string os = "macos";
#else
    std::string os = "linux";
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
    std::string arch = "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
    std::string arch = "x86_64";
#else
    std::string arch = "unknown";
#endif
    return os + "/" + arch;
}

} // namespace

ARK_DEFINE_NATIVE_PLUGIN("cpp-sysinfo", "1.0.0", "Fast native C++20 system summary (sysbrief)", [](ark::native::Plugin& p) {
    p.command("sysbrief", "Print a compact Ark & system summary table",
              [](ark::native::Context& ctx, const std::vector<std::string>& args) -> int {
                  bool plain = false;
                  bool asJson = false;
                  for (size_t i = 1; i < args.size(); i++) {
                      if (args[i] == "--plain") plain = true;
                      else if (args[i] == "--json") asJson = true;
                  }

                  std::string arkVer = ctx.arkVersion();
                  std::string plat = hostPlatform();
                  unsigned cores = std::thread::hardware_concurrency();
                  std::string cwd = ctx.cwd();
                  std::string user = ctx.env("USER");
                  if (user.empty()) user = ctx.env("USERNAME");
                  if (user.empty()) user = "unknown";

                  if (plain) {
                      ctx.writeStdout("ark=" + arkVer + " platform=" + plat +
                                      " cores=" + std::to_string(cores) +
                                      " user=" + user + " cwd=" + cwd + "\n");
                      return 0;
                  }

                  std::string json =
                      "{\"ark\":\"" + jsonEscape(arkVer) + "\","
                      "\"platform\":\"" + jsonEscape(plat) + "\","
                      "\"cores\":" + std::to_string(cores) + ","
                      "\"user\":\"" + jsonEscape(user) + "\","
                      "\"cwd\":\"" + jsonEscape(cwd) + "\"}";

                  if (asJson) {
                      ctx.writeStdout(json + "\n");
                      return 0;
                  }
                  if (!ctx.printJsonTable(json)) {
                      ctx.writeStdout(json + "\n");
                  }
                  return 0;
              });

    p.completer("sysbrief", [](ark::native::Context&, const std::string&,
                               const std::vector<std::string>&, int, const std::string&) {
        ark::native::CompleteResult r;
        r.suppressFiles = true;
        r.items = {
            {"--json",  "Print raw JSON object"},
            {"--plain", "Print single-line key=value summary"},
        };
        return r;
    });
})
