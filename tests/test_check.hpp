#ifndef SHM_IPC_TEST_CHECK_HPP
#define SHM_IPC_TEST_CHECK_HPP

#include <cstdlib>
#include <iostream>
#include <string_view>

namespace shm_ipc_test {

inline void check(bool condition, std::string_view expr, std::string_view file, int line) noexcept {
    if (!condition) {
        std::cerr << "CHECK FAILED at " << file << ": " << line << expr << "\n";
        std::abort();
    }
}

} // namespace shm_ipc_test

#define SHM_CHECK(expr) ::shm_ipc_test::check(static_cast<bool>(expr), #expr, __FILE__, __LINE__)

#endif
