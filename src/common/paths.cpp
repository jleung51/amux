#include "common/paths.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <stdexcept>

namespace amux {
namespace fs = std::filesystem;

namespace {
fs::path env_or(const char* name, const fs::path& fallback) {
  const char* v = std::getenv(name);
  return (v != nullptr && *v == '/') ? fs::path(v) : fallback;
}

fs::path home() {
  const char* h = std::getenv("HOME");
  return h != nullptr ? fs::path(h) : fs::path("/tmp");
}

void make_private_dir(const fs::path& p) {
  fs::create_directories(p);
  struct stat st {};
  if (::stat(p.c_str(), &st) != 0) throw std::runtime_error("cannot stat " + p.string());
  if (st.st_uid != ::getuid()) throw std::runtime_error(p.string() + " is owned by another user");
  ::chmod(p.c_str(), 0700);
}
}  // namespace

Paths Paths::from_environment() {
  Paths p;
  p.runtime_dir = env_or("XDG_RUNTIME_DIR", fs::path("/tmp") / ("amux-" + std::to_string(::getuid()))) / "amux";
  p.state_dir = env_or("XDG_STATE_HOME", home() / ".local" / "state") / "amux";
  return p;
}

void Paths::ensure() const {
  make_private_dir(runtime_dir);
  make_private_dir(runtime_dir / "shims");
  make_private_dir(state_dir);
  make_private_dir(state_dir / "scrollback");
}

}  // namespace amux
