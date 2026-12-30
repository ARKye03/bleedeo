# Source this from anywhere in the checkout, after scripts/deps.sh.
BLOOD_CC=$(git rev-parse --show-toplevel)/third_party/wgpu-clang
export BLOOD_CC
command -v blood >/dev/null || export PATH="$HOME/.blood/bin:$PATH"
