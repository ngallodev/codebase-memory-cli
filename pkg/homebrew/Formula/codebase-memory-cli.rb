class CodebaseMemoryCli < Formula
  desc "Fast code intelligence engine for AI coding agents"
  homepage "https://github.com/DeusData/codebase-memory-mcp"
  version "0.10.3"
  license "MIT"

  # No prebuilt arm64 binary is published; build from source on arm64.
  depends_on arch: :x86_64

  on_macos do
    on_intel do
      url "https://github.com/DeusData/codebase-memory-mcp/releases/download/v#{version}/codebase-memory-cli-darwin-amd64.tar.gz"
      sha256 "1107fea28285823e1436e4f38a4e00a0b472d8a43c379da7dfd200c914a4b9dd"
    end
  end

  on_linux do
    on_intel do
      url "https://github.com/DeusData/codebase-memory-mcp/releases/download/v#{version}/codebase-memory-cli-linux-amd64.tar.gz"
      sha256 "74997fb0934e70a22f20c2e112fb4d883867dc1f01a7bcdc94cf86d13b5cbd31"
    end
  end

  def install
    bin.install "codebase-memory-cli"
    # Third-party attribution bundle (present in archives since v0.8.1)
    doc.install "THIRD_PARTY_NOTICES.md" if File.exist?("THIRD_PARTY_NOTICES.md")
  end

  def caveats
    <<~EOS
      Run the following to configure your coding agents:
        codebase-memory-cli install

      To tap this formula directly:
        brew tap deusdata/codebase-memory-cli https://github.com/DeusData/codebase-memory-mcp
        brew install codebase-memory-cli
    EOS
  end

  test do
    assert_match "codebase-memory-cli", shell_output("#{bin}/codebase-memory-cli --version")
  end
end
