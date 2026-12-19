class Kaze < Formula
  desc "Ultra-strict systems programming language for AI and machines"
  homepage "https://github.com/sofuu-runtime/kaze"
  url "https://github.com/sofuu-runtime/kaze/releases/download/v1.0.0/kaze-1.0.0-src.tar.gz"
  sha256 "95edbe804ca727addfce52de2c8e80e70029607abdc38b42ca25b774cfc6f0c9"
  license "MIT"

  depends_on "make" => :build
  uses_from_macos "python" => :build

  def install
    # Build the unified CLI (compiler, verifier, runtime and embedded stdlib in
    # one executable), then install the conventional prefix layout: bin/kaze,
    # lib/kaze/libkaze_*.a and share/kaze/std/*.kaze.
    system "bash", "scripts/build-cli.sh"
    system "bash", "scripts/install.sh", "--no-build", "--prefix=#{prefix}"
  end

  test do
    (testpath/"test.kaze").write <<~EOS
      use "std/nn"
      use "std/optim"
      use "std/data"
      use "std/ml"
      use "std/json"

      action main():
          return 42
    EOS
    assert_match "42", shell_output("#{bin}/kaze run test.kaze")
    assert_match "check: ok", shell_output("#{bin}/kaze check test.kaze")
  end
end
