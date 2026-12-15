// #define ONLINE_JUDGE
#include "bits/stdc++.h"
using namespace std;
#if !defined(mhnd01s) || defined(ONLINE_JUDGE)
#define print(...) ((void)0)
#endif
using ll = long long;
void solve();
signed main() {
    cin.tie(0)->sync_with_stdio(0);
    cin.exceptions(cin.failbit);
    int t = 1;
    cin >> t;
    while(t--) {
        solve();
        if(t) cout << '\n';
    }return 0;
}

void solve() {
    int n; string s; cin >> n >> s;
    vector<int> v(n);
    iota(v.begin(), v.end(), 0);
    for (auto &i : v) i = i+2;
    print(s, n, s);
}
