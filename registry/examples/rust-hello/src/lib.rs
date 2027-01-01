use ark_plugin_sdk::native::{CompleteResult, Completion};

ark_plugin_sdk::export_native_plugin!(
    "rust-hello",
    "1.0.0",
    "In-process native Rust starter plugin for Ark Shell",
    |p| {
        p.command("rust-hi", "Greet from an in-process Rust native plugin", |ctx, args| {
            let who = args.get(1).map(String::as_str).unwrap_or("ark");
            if who == "--version" || who == "-v" {
                ctx.write_stdout(format!("rust-hello 1.0.0 (ark {})\n", ctx.ark_version()));
                return 0;
            }
            ctx.write_stdout(format!(
                "Hello from native Rust, {who}! (ark {}, cwd: {})\n",
                ctx.ark_version(),
                ctx.cwd()
            ));
            0
        });

        p.completer("rust-hi", |_ctx, _cmd, _words, _idx, _cur| {
            CompleteResult::items(vec![
                Completion::new("world", "Greet the world"),
                Completion::new("ark", "Greet Ark Shell"),
                Completion::new("--version", "Print rust-hello version"),
            ])
            .suppress_files(true)
        });
    }
);
