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

Prefer c_maglev for many servers and high QPS, and add or remove servers in one batch if possible, because each change moves some extra requests. Prefer c_hrw for fewer servers, or when servers and weights change frequently. When a server fails but is not removed from the naming service, both only move the requests to that server.
