// max_vault_tool: command-line harness for the vault, used by the cross-compatibility checks with Python.
// The passphrase comes from the environment (MAX_VAULT_PASSPHRASE, MAX_VAULT_NEWPASS) so it never appears in argv.
// This tool is for throwaway vaults in temp folders; never point it at real data.
//
//   max_vault_tool create <dir> [--kdf m,t,p] [--no-dpapi] [--core F] [--week F] [--secrets F]
//   max_vault_tool read   <dir> <core|week|secrets> <outfile>
//   max_vault_tool write  <dir> <core|week|secrets> <infile>
//   max_vault_tool chpass <dir> [--kdf m,t,p]        (new passphrase in MAX_VAULT_NEWPASS)
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "vault/vault.hpp"

using namespace max;

namespace {
std::string env(const char* name) {
  const char* v = std::getenv(name);
  return v ? v : "";
}
Bytes slurp(const char* path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error(std::string("cannot read ") + path);
  return Bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: max_vault_tool create|read|write|chpass <dir> ...\n");
    return 2;
  }
  std::string cmd = argv[1];
  std::filesystem::path dir = widen(argv[2]);
  VaultOptions opts;
  std::map<std::string, Bytes> initial;
  std::vector<std::string> rest;
  try {
    for (int i = 3; i < argc; ++i) {
      std::string a = argv[i];
      if (a == "--no-dpapi") opts.use_dpapi = false;
      else if (a == "--kdf" && i + 1 < argc) {
        unsigned m = 0, t = 0, p = 0;
        if (std::sscanf(argv[++i], "%u,%u,%u", &m, &t, &p) != 3) throw std::runtime_error("bad --kdf");
        opts.kdf = {m, t, p};
        opts.allow_weak_kdf_for_tests = true;
      } else if ((a == "--core" || a == "--week" || a == "--secrets") && i + 1 < argc) {
        initial[a.substr(2)] = slurp(argv[++i]);
      } else {
        rest.push_back(a);
      }
    }
    Vault v(dir, opts);
    std::string pass = env("MAX_VAULT_PASSPHRASE");
    if (cmd == "create") {
      v.create(pass, initial);
      std::puts("created");
    } else if (cmd == "read" && rest.size() == 2) {
      v.unlock(pass);
      auto data = v.read(rest[0]);
      if (!data) {
        std::puts("missing");
        return 3;
      }
      std::ofstream out(rest[1], std::ios::binary);
      out.write(reinterpret_cast<const char*>(data->data()), static_cast<std::streamsize>(data->size()));
      std::printf("read %zu bytes\n", data->size());
    } else if (cmd == "write" && rest.size() == 2) {
      v.unlock(pass);
      v.write(rest[0], slurp(rest[1].c_str()));
      std::puts("written");
    } else if (cmd == "chpass") {
      v.change_passphrase(pass, env("MAX_VAULT_NEWPASS"));
      std::puts("changed");
    } else {
      std::fprintf(stderr, "bad command\n");
      return 2;
    }
    v.lock();
  } catch (const WrongPassphrase& e) {
    std::fprintf(stderr, "error: WrongPassphrase: %s\n", e.what());
    return 10;
  } catch (const VaultCorrupt& e) {
    std::fprintf(stderr, "error: VaultCorrupt: %s\n", e.what());
    return 11;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
  return 0;
}
