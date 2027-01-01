class Ark < Formula
  desc "Native C++20 multi-language shell (Bash, Zsh, Fish, PowerShell, Nu) with Rust/C++ plugin SDKs"
  homepage "https://github.com/Hexadecimall/arkshell"
  url "https://github.com/Hexadecimall/arkshell/archive/refs/tags/v0.8.0.tar.gz"
  license "MIT"
  head "https://github.com/Hexadecimall/arkshell.git", branch: "main"

  def install
    system "make", "CXX=#{ENV.cxx}"
    bin.install "ark"
    bin.install "assh"
    (share/"ark/sdk").install Dir["sdk/*"]
  end

  def caveats
    <<~EOS
      To provision your config file (~/.config/ark/ark.config):
        ark --setup

      To set ark as your login shell:
        echo #{opt_bin}/ark | sudo tee -a /etc/shells
        chsh -s #{opt_bin}/ark
    EOS
  end

  test do
    assert_match "ark 0.8.0", shell_output("#{bin}/ark --version")
    assert_equal "1024\n", shell_output("#{bin}/ark -c 'echo $((2**10))'")
    assert_equal "HELLO\n", shell_output("#{bin}/ark -c '\"hello\".ToUpper()'")
  end
end
