// Unit tests for Ark's plugin registry engine: SHA-256, semver, URL safety,
// JSON parsing, search ranking, and validation of the repo's registry/plugins.json.
#include "plugin_registry.h"
#include "platform.h"
#include "win_compat.h"

#include <cassert>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#ifndef _WIN32
#include <unistd.h>
#endif
#include <vector>

static void test_sha256_nist_vectors() {
    // Empty string
    assert(arkregistry::sha256Hex("") ==
           "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    // "abc"
    assert(arkregistry::sha256Hex("abc") ==
           "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    // Multi-block 448-bit NIST vector
    assert(arkregistry::sha256Hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
           "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

    // File hashing
    std::string tmp = platform::tempDir();
    for (char& ch : tmp) if (ch == '\\') ch = '/';
    std::string p = tmp + "/ark_sha_test_" + std::to_string((long)getpid()) + ".txt";
    {
        std::ofstream out(p, std::ios::binary | std::ios::trunc);
        out << "abc";
    }
    assert(arkregistry::sha256File(p) ==
           "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    std::remove(p.c_str());
}

static void test_semver_comparison() {
    assert(arkregistry::compareSemver("0.8.0", "0.8.0") == 0);
    assert(arkregistry::compareSemver("v1.2.3", "1.2.3") == 0);
    assert(arkregistry::compareSemver("1.2.4", "1.2.3") > 0);
    assert(arkregistry::compareSemver("1.10.0", "1.2.9") > 0);
    assert(arkregistry::compareSemver("0.7.9", "0.8.0") < 0);
    assert(arkregistry::compareSemver("2.0.0", "1.99.99") > 0);

    assert(arkregistry::satisfiesMinVersion("0.8.0", ""));
    assert(arkregistry::satisfiesMinVersion("0.8.0", "0.8.0"));
    assert(arkregistry::satisfiesMinVersion("0.9.0", "0.8.0"));
    assert(!arkregistry::satisfiesMinVersion("0.7.5", "0.8.0"));
}

static void test_url_policy() {
    unsetenv("ARK_PLUGIN_ALLOW_INSECURE_HTTP");
    assert(arkregistry::isAllowedRegistryUrl("https://raw.githubusercontent.com/Hexadecimall/arkshell/main/registry/plugins.json"));
    assert(arkregistry::isAllowedRegistryUrl("file:///tmp/plugins.json"));
    assert(arkregistry::isAllowedRegistryUrl("http://localhost:8080/plugins.json"));
    assert(arkregistry::isAllowedRegistryUrl("http://127.0.0.1:9000/plugins.json"));
    assert(arkregistry::isAllowedRegistryUrl("/tmp/local-plugins.json"));
    assert(!arkregistry::isAllowedRegistryUrl("http://example.com/plugins.json"));
    assert(!arkregistry::isAllowedRegistryUrl("ftp://example.com/plugins.json"));
    assert(!arkregistry::isAllowedRegistryUrl(""));

    setenv("ARK_PLUGIN_ALLOW_INSECURE_HTTP", "1", 1);
    assert(arkregistry::isAllowedRegistryUrl("http://example.com/plugins.json"));
    unsetenv("ARK_PLUGIN_ALLOW_INSECURE_HTTP");
}

static void test_parse_and_rank() {
    const std::string sample = R"({
      "schema_version": 1,
      "plugins": [
        {
          "name": "quick-marks",
          "version": "1.2.0",
          "author": "arkshell",
          "description": "Fast directory bookmarks",
          "kind": "ark",
          "lang": "ark",
          "repo": "https://github.com/example/quick-marks",
          "subdir": "plugin",
          "tags": ["navigation", "bookmarks"],
          "platforms": ["macos", "linux", "windows"],
          "artifacts": {
            "macos-arm64": {
              "url": "https://example.com/qm.dylib",
              "sha256": "ABCDEF0123456789"
            }
          }
        },
        {
          "name": "../evil-escape",
          "version": "0.1.0",
          "repo": "https://example.com/evil"
        },
        {
          "name": "bad-subdir",
          "version": "0.1.0",
          "repo": "https://example.com/x",
          "subdir": "../../etc"
        }
      ]
    })";

    std::vector<arkregistry::RegistryPlugin> list;
    std::string err;
    bool parsedSample = arkregistry::parseRegistryJson(sample, "test", list, err);
    assert(parsedSample);
    // Unsafe name and unsafe subdir entries must be rejected silently
    assert(list.size() == 1);
    const auto& p = list[0];
    assert(p.name == "quick-marks");
    assert(p.version == "1.2.0");
    assert(p.subdir == "plugin");
    assert(p.registryName == "test");
    assert(p.artifacts.size() == 1);
    assert(p.artifacts[0].first == "macos-arm64");
    assert(p.artifacts[0].second.sha256 == "abcdef0123456789");

    // Search scoring hierarchy
    int sExact = arkregistry::scorePluginMatch(p, "quick-marks");
    int sPrefix = arkregistry::scorePluginMatch(p, "quick");
    int sSub = arkregistry::scorePluginMatch(p, "marks");
    int sTag = arkregistry::scorePluginMatch(p, "navigation");
    int sDesc = arkregistry::scorePluginMatch(p, "directory");
    int sNone = arkregistry::scorePluginMatch(p, "zzznomatch");
    assert(sExact > sPrefix);
    assert(sPrefix > sSub);
    assert(sSub > sTag);
    assert(sTag > sDesc);
    assert(sDesc > 0);
    assert(sNone == 0);

    // Malformed JSON must return false
    std::vector<arkregistry::RegistryPlugin> bad;
    bool parsedBad1 = arkregistry::parseRegistryJson("{not json", "bad", bad, err);
    assert(!parsedBad1);
    bool parsedBad2 = arkregistry::parseRegistryJson("{\"schema_version\":1}", "bad", bad, err);
    assert(!parsedBad2);
}

static void test_official_registry_json_is_valid() {
    std::ifstream in("registry/plugins.json");
    assert(in.is_open());
    std::ostringstream ss;
    ss << in.rdbuf();
    std::vector<arkregistry::RegistryPlugin> list;
    std::string err;
    bool parsedOff = arkregistry::parseRegistryJson(ss.str(), "official", list, err);
    assert(parsedOff);
    assert(list.size() >= 4);

    auto has = [&](const std::string& nm) {
        for (const auto& p : list) if (p.name == nm) return true;
        return false;
    };
    assert(has("hello-ark"));
    assert(has("quick-marks"));
    assert(has("cpp-sysinfo"));
    assert(has("rust-hello"));
}

static void test_prebuilt_binaries_parsing() {
    const std::string json = R"({
      "schema_version": 1,
      "plugins": [
        {
          "name": "fast-native",
          "version": "1.2.0",
          "kind": "native-lib",
          "lang": "rust-native",
          "description": "Prebuilt native plugin",
          "binaries": {
            "macos-arm64": {
              "url": "https://example.com/fast-native-macos-arm64.dylib",
              "sha256": "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
            },
            "windows-x86_64": {
              "url": "https://example.com/fast-native-windows-x86_64.dll",
              "sha256": "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
            }
          }
        }
      ]
    })";
    std::vector<arkregistry::RegistryPlugin> list;
    std::string err;
    bool parsedBin = arkregistry::parseRegistryJson(json, "test", list, err);
    assert(parsedBin);
    assert(list.size() == 1);
    assert(list[0].artifacts.size() == 2);
    assert(list[0].artifacts[0].first == "macos-arm64");
    assert(list[0].artifacts[0].second.sha256 == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    assert(list[0].artifacts[1].first == "windows-x86_64");
}

int main() {
    test_sha256_nist_vectors();
    test_semver_comparison();
    test_url_policy();
    test_parse_and_rank();
    test_prebuilt_binaries_parsing();
    test_official_registry_json_is_valid();
    assert(!arkregistry::hostPlatformKey().empty());
    std::cout << "plugin_registry_test: all checks passed\n";
    return 0;
}
