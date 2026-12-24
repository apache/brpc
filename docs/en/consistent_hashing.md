# consistent hashing

This document has not yet been translated into English.

Please refer to the [Chinese version](../cn/consistent_hashing.md) for the full content.

Contributions to translate this document are welcome. See [TRANSLATING](TRANSLATING) for guidelines.

# Weighted consistent hashing

`c_murmurhash`, `c_md5` and `c_ketama` give each server the same number of virtual nodes and do not support weights. If virtual nodes were proportional to weights, the traffic to a server with k virtual nodes would deviate by about 1/sqrt(k): fewer virtual nodes make weights inaccurate, and more make the hash ring expensive to build and store. Therefore we provide two other algorithms that support weights. Weights are set in the same way as [wrr](client.md#wrr), and Controller::set_request_code is required as well.

- [c_maglev](client.md#c_maglev): servers take turns by weight to fill a lookup table of fixed size, and a selection just looks up the table.
- [c_hrw](client.md#c_hrw): each server computes a value from the request and its own address and weight, and the server with the highest value is selected.

The differences are:

| | c_maglev | c_hrw |
|---|---|---|
| Cost of selection | O(1) | O(N), where N is the number of servers |
| Cost of changing servers | Rebuild the table | Negligible |
| Deviation from weights | About 1/slots | No systematic deviation |
| Monotonicity | Approximate, a few requests move between old servers | Yes |

The following table shows results of a single test with 600 servers of the same weight, for reference only. "Moved" is the percentage of requests whose destinations changed. The theoretical minimums for adding 1 and 30 servers are 0.17% and 4.76%.

| | Selection | Adding 600 servers | Moved by adding 1 server | Moved by adding 30 servers |
|---|---|---|---|---|
| c_maglev (table_size=65537) | 0.14us | 3.7ms | 0.96% | 7.21% |
| c_maglev (table_size=655373) | - | - | 0.40% | 5.48% |
| c_hrw | 1.4us | 0.3ms | 0.17% | 4.78% |

## How to choose

c_hrw is recommended in general: traffic strictly follows the weights, the fewest requests are moved when servers change, and there is nothing to tune. The price is the cost of selection, which is about 2.4ns per server. The CPU needed by a client can be estimated by `QPS * number of servers * 2.4ns`:

| QPS of a client | Servers | CPU used by selection in c_hrw | Recommended |
|---|---|---|---|
| 500 | 600 | about 0.1% of a core | c_hrw |
| 20,000 | 600 | about 3% of a core | c_hrw |
| 300,000 | 600 | about 43% of a core | c_maglev |
| 100,000 | 5000 | about 1.2 cores | c_maglev with a larger table_size |

Add or remove servers in one batch if possible when using c_maglev, because each change moves some extra requests. When a server fails but is not removed from the naming service, both only move the requests to that server.

Weights can be adjusted dynamically without extra settings. If the ratios between weights are not changed, destinations of requests are not changed either. c_hrw is recommended when weights are adjusted frequently, because it moves fewer requests and has no table to rebuild.

When weights change, the naming service removes servers with old weights before adding them with new ones. As in wrr, these servers can't be selected in between, and requests may fail with ENODATA if weights of all servers are changed at the same time. Set -weighted_hashing_remove_delay_ms to a positive number (e.g. 1000) to avoid this: the removal and the following addition are merged into one switch. The price is that a removed server may still be selected within the delay if its connection is still valid and no servers are added. Connections to servers that are really gone are closed, so these servers are not selected.

If the same requests do not have to go to the same server, use other algorithms such as [wrr](client.md#wrr). Neither of the two bounds the load of a server. When a few keys take most of the traffic, the servers of these keys may be overloaded. Consider [c_murmurhash_bl](client.md#c_murmurhash_bl) in this case, which does not support weights.
