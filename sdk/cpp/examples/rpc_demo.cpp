#include "ark_plugin.hpp"

int main() {
    using namespace ark::rpc;

    return Plugin("cpp-rpc-demo", "0.1.0")
        .description("Out-of-process JSON-RPC 2.0 C++ plugin example")
        .chromePill("bottom-left", "cpp-rpc", "C++ RPC", "blue")
        .highlightRule("^cpp-rpc$", "blue")
        .command("cpp-rpc", [](const CommandCtx& ctx) {
            std::string sub = ctx.argv.empty() ? "hello" : ctx.argv[0];
            if (sub == "table") {
                json::Value row = json::Value::object();
                row.set("plugin", json::Value::str("cpp-rpc-demo"));
                row.set("mode", json::Value::str("json-rpc"));
                row.set("lang", json::Value::str("C++20"));
                return Response::table(json::Value::array({std::move(row)}));
            }
            if (sub == "stream") {
                ctx.stream.stdoutText("cpp-rpc stream: chunk 1\n");
                return Response::text("cpp-rpc stream: done\n");
            }
            if (sub == "env") {
                Response r = Response::text("set CPP_RPC_VAR=from_cpp_rpc\n");
                r.setEnv("CPP_RPC_VAR", "from_cpp_rpc");
                return r;
            }
            return Response::text("cpp-rpc: " + sub + " (cwd=" + ctx.cwd + ")\n");
        })
        .completer("cpp-rpc", [](const CompleteCtx&) {
            return CompleteResponse{
                {{"hello", "print RPC greeting"},
                 {"table", "render structured table"},
                 {"stream", "stream output live"},
                 {"env", "set CPP_RPC_VAR"}},
                /*suppressFiles=*/true,
            };
        })
        .run();
}
