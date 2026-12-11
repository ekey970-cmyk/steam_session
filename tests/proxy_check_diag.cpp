#include "db/database.h"
#include "http/proxy_pool.h"
#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>
#include <vector>
int main() {
  AccountPool accounts; ProxyPool proxies;
  auto loaded = Database::load_directory("testdata", accounts, proxies);
  if (!loaded) { std::cerr << loaded.error() << "\n"; return 1; }
  std::cout << "proxies=" << proxies.size() << " free=" << proxies.available() << "\n";
  for (int i = 0; i < 5; ++i) {
    auto l = proxies.acquire_for("seq"+std::to_string(i), std::chrono::seconds(2));
    if (!l) { std::cout << "acq fail " << proxy_acquire_error_name(l.error()) << "\n"; continue; }
    auto t0 = std::chrono::steady_clock::now();
    bool ok = l->proxy().check();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-t0).count();
    std::cout << "seq port=" << l->proxy().port << " check=" << (ok?"OK":"FAIL") << " ms=" << ms << "\n";
    if (!ok) l->mark_dead(); else l->release();
  }
  std::cout << "after seq dead=" << proxies.dead() << " free=" << proxies.available() << "\n";
  std::atomic<int> okc{0}, failc{0}, acqfail{0};
  std::vector<std::thread> th;
  for (int i = 0; i < 100; ++i) {
    th.emplace_back([&, i]{
      auto l = proxies.acquire_for("p"+std::to_string(i), std::chrono::seconds(8));
      if (!l) { ++acqfail; return; }
      bool ok = l->proxy().check();
      if (ok) { ++okc; } else { ++failc; l->mark_dead(); }
    });
  }
  for (auto& t: th) t.join();
  std::cout << "parallel100 check_ok=" << okc.load() << " check_fail=" << failc.load()
            << " acq_fail=" << acqfail.load()
            << " dead=" << proxies.dead() << " busy=" << proxies.busy()
            << " free=" << proxies.available() << "\n";
}
