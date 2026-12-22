#include "compiler.hpp"

#include "hex.hpp"
#include "isolated.hpp"
#include "keccak256.hpp"

#include <filesystem>
#include <regex>

namespace dcn::contracts
{
namespace
{
std::string envOr(const char* key, const std::string& d = "")
{
    auto x = std::getenv(key);
    return x ? x : d;
}
std::string digest(const std::string& text)
{
    uint8_t bytes[32];
    crypto::Keccak256::getHash(reinterpret_cast<const uint8_t*>(text.data()), text.size(), bytes);
    return chain::bytesToHex(bytes);
}
void validName(const std::string& unit)
{
    check(!unit.empty() && unit.size() <= 256 && !unit.ends_with('/') && unit.find_first_of("\\:") == unit.npos &&
              unit.front() != ' ' && unit.back() != ' ' &&
              std::ranges::none_of(unit, [](unsigned char ch) { return ch < 32 || ch == 127; }),
          "Invalid source unit");
    std::istringstream stream(unit);
    for (std::string s; std::getline(stream, s, '/');)
        check(!s.empty() && s != "." && s != ".." && s != "__proto__" && s != "prototype" && s != "constructor",
              "Expected a relative virtual path");
}
std::vector<std::string> command(const std::string& mode, const std::string& version)
{
    if (mode == "container")
    {
        auto image = envOr("DCN_COMPILER_IMAGE");
        check(std::regex_match(image, std::regex("sha256:[0-9a-f]{64}")), "Expected a pinned local compiler image");
        return {"docker",
                "run",
                "--rm",
                "--pull=never",
                "--network=none",
                "--read-only",
                "--log-driver=none",
                "--ulimit=nofile=64:64",
                "--cap-drop=ALL",
                "--security-opt=no-new-privileges",
                "--pids-limit=32",
                "--user=65534:65534",
                "--memory=512m",
                "--memory-swap=512m",
                "--cpus=1",
                "-i",
                image,
                "timeout",
                "28",
                "node",
                "--max-old-space-size=320",
                "/worker/src/solc-child.cjs",
                version};
    }
    if (mode != "local") fail(403, "Use locally compiled bytecode", "compiler_disabled");
    const auto key = "DCN_SOLC_" + version.substr(4);
    if (auto exe = envOr(key.c_str()); !exe.empty())
    {
        auto versionText = native::runIsolated({exe, "--version"}, "");
        check(versionText.contains("Version: " + version + "+"), "Incorrect compiler version");
        return {exe, "--standard-json", "--no-import-callback"};
    }
    namespace fs = std::filesystem;
    auto root = fs::absolute(envOr("DCN_COMPILER_ROOT", "contracts"));
    auto js = (root / "src/solc-child.cjs").string();
    auto deps = (root / "node_modules").string();
    std::vector<std::string> args {
        envOr("DCN_NODE", "node"), "--experimental-permission", "--allow-fs-read=" + js, "--allow-fs-read=" + deps};
    // A symlinked dependency directory also needs the resolved path. Each
    // grant must occur only once in the Node permission table.
    const auto resolved = fs::canonical(deps).string();
    if (resolved != deps) args.push_back("--allow-fs-read=" + resolved);
    args.insert(args.end(), {"--max-old-space-size=320", js, version});
    return args;
}
} // namespace
J compileContract(const J& req, const std::string& mode)
{
    fields(req,
           {"sources", "entry", "contract", "compiler", "optimizer", "runs", "via_ir", "evm_version", "libraries"});
    auto entry = req.at("entry").get<std::string>(), name = req.at("contract").get<std::string>();
    validName(entry);
    check(name.size() <= 128 && std::regex_match(name, std::regex("[A-Za-z_$][a-zA-Z0-9_$]*")), "Invalid contract");
    const auto version = req.value("compiler", "0.8.30"), evm = req.value("evm_version", "shanghai");
    check(std::find(compilers.begin(), compilers.end(), version) != compilers.end(), "Unsupported compiler");
    check(evm == "paris" || evm == "shanghai" || evm == "cancun", "Unsupported EVM version");
    check(!req.contains("runs") || (req["runs"].is_number_integer() && req["runs"] >= 0 && req["runs"] <= 1000000),
          "Invalid runs");
    const J& sources = req.at("sources");
    check(sources.is_object() && sources.size() <= 128 && sources.contains(entry), "Expected entry in sources");
    J units = J::object(), hashes = J::object();
    size_t size = 0;
    for (auto& [unit, src] : sources.items())
    {
        validName(unit);
        check(src.is_string(), "Expected source text");
        const auto& text = src.get_ref<const std::string&>();
        size += text.size();
        if (size > 1048576) fail(413, "Sources exceed 1 MiB", "too_large");
        units[unit] = {{"content", src}};
        hashes[unit] = digest(text);
    }
    J libs = req.value("libraries", J::object());
    check(libs.is_object(), "Invalid libraries");
    for (const auto& [unit, list] : libs.items())
    {
        check(sources.contains(unit) && list.is_object(), "Invalid library unit");
        for (const auto& [k, loc] : list.items())
        {
            check(k.size() <= 128 && !k.empty(), "Invalid library name");
            address(loc);
        }
    }
    const J selection = {"abi", "metadata", "evm.bytecode.object", "evm.deployedBytecode.object"};
    J settings = {{"evmVersion", evm},
                  {"viaIR", req.value("via_ir", false)},
                  {"libraries", libs},
                  {"optimizer", {{"enabled", req.value("optimizer", true)}, {"runs", req.value("runs", 200)}}},
                  {"outputSelection", {{entry, {{name, selection}}}}}};
    J input = {{"language", "Solidity"}, {"sources", units}, {"settings", settings}};
    using Ordered = nlohmann::ordered_json;
    Ordered output;
    try
    {
        output = Ordered::parse(native::runIsolated(command(mode, version), input.dump()));
    }
    catch (const Error&)
    {
        throw;
    }
    catch (...)
    {
        fail(422, "Compiler failed or exceeded its time, output or memory limit", "compiler_failure");
    }
    J warnings = J::array();
    std::string fatal;
    for (const auto& err : output.value("errors", Ordered::array()))
    {
        std::string diag;
        for (auto key : {"severity", "type", "errorCode"})
        {
            const auto part = err.value(key, "");
            if (std::regex_match(part, std::regex("[A-Za-z0-9_]{1,48}"))) diag += (diag.empty() ? "" : " ") + part;
        }
        if (err.value("severity", "") == "error" && fatal.size() < 4096) fatal += diag + "\n";
        if (warnings.size() < 16) warnings.push_back(diag);
    }
    if (!fatal.empty()) fail(422, fatal, "compilation_error");
    auto& compiled = output["contracts"][entry][name];
    auto& bytes = compiled["evm"]["bytecode"]["object"];
    if (!bytes.is_string() || bytes.get_ref<const std::string&>().empty() ||
        bytes.get_ref<const std::string&>().find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
        fail(422, "Expected a concrete linked contract", "no_bytecode");
    Ordered artifact = {{"compiler", version},
                        {"abi", compiled["abi"]},
                        {"bytecode", "0x" + bytes.get<std::string>()},
                        {"runtime_template", "0x" + compiled["evm"]["deployedBytecode"]["object"].get<std::string>()},
                        {"source_hashes", hashes}};
    const auto hash = digest(artifact.dump());
    artifact["artifact_hash"] = hash;
    // Metadata is supplementary. Keep the existing artifact identity byte-for-byte.
    J licenses = J::object();
    if (compiled["metadata"].is_string())
    {
        const auto info = J::parse(compiled["metadata"].get<std::string>(), nullptr, false);
        J linked = J::object();
        if (info.is_object() && info.contains("sources") && info.at("sources").is_object())
            for (const auto& [unit, source] : info.at("sources").items())
                if (hashes.contains(unit) && source.contains("keccak256") && source.at("keccak256") == hashes.at(unit))
                {
                    linked[unit] = hashes.at(unit);
                    if (source.contains("license") && source.at("license").is_string() &&
                        source.at("license").get_ref<const std::string&>().size() <= 256)
                        licenses[unit] = source.at("license");
                }
        artifact["metadata_source_hashes"] = linked;
    }
    artifact["source_licenses"] = licenses;
    artifact["warnings"] = warnings;
    return J(artifact);
}
} // namespace dcn::contracts
