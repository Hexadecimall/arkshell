#include "ark_native_plugin.hpp"

ARK_DEFINE_NATIVE_PLUGIN("cpp-native-demo", "0.1.0", "In-process native C++ Ark plugin example", [](ark::native::Plugin& p) {
    p.chromePill("bottom-left", "cpp-native", "C++ ready", "magenta")
     .highlightRule("^cpp-native$", "magenta")
     .command("cpp-native", "Demo in-process native C++ command",
              [](ark::native::Context& ctx, const std::vector<std::string>& args) {
                  std::string sub = args.size() > 1 ? args[1] : "hello";
                  if (sub == "table") {
                      ctx.printJsonTable(R"([{"plugin":"cpp-native-demo","mode":"in-process","abi":1}])");
                      return 0;
                  }
                  if (sub == "env") {
                      ctx.setEnv("CPP_NATIVE_VAR", "from_native_cpp");
                      ctx.writeStdout("set CPP_NATIVE_VAR=from_native_cpp\n");
                      return 0;
                  }
                  ctx.writeStdout("cpp-native: " + sub + " (cwd=" + ctx.cwd() + ")\n");
                  return 0;
              })
     .completer("cpp-native", [](ark::native::Context&, const std::string&,
                                 const std::vector<std::string>&, int, const std::string&) {
         return ark::native::CompleteResult{
             {{"hello", "print native greeting"},
              {"table", "render structured Nu-style table"},
              {"env", "export CPP_NATIVE_VAR"}},
             /*suppressFiles=*/true,
         };
     })
     .keybind("alt-n", [](ark::native::Context& ctx, const std::string&) {
         ctx.editorSetBuffer("cpp-native table");
         return 0;
     });
})
