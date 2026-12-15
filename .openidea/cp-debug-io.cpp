#include <cstdio>
__attribute__((constructor)) static void __cp_debug_redirect_io() {
    std::freopen("in", "r", stdin);
}
