// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef CARDINALSEMI_CORENETWORK_DNS_H
#define CARDINALSEMI_CORENETWORK_DNS_H

#include <stdint.h>

#include "net_priv.h"

#define DNS_PORT (53)

// Encode a dotted hostname into DNS wire format (length-prefixed labels plus a
// trailing zero byte). Returns encoded length, or negative on invalid name /
// buffer too small.
int dns_encode_name(const char *name, uint8_t *out, int out_cap);

// Build a recursive A-record query for `name` with transaction id `qid` (host
// order) into `out` (`out_cap` bytes). Returns the query length, or negative.
int dns_build_query(uint16_t qid, const char *name, uint8_t *out, int out_cap);

// Parse a DNS response in `buf` (`len` bytes) for `qid` (host order), checking
// that it is a NOERROR response to a standard A/IN question, skipping the
// question section and scanning answers for the first IN A record. On success
// writes the IPv4 address (network byte order) to `ip_out_be` and returns 0;
// negative if malformed, mismatched id, non-response/error RCODE, wrong
// question type/class, or no A record.
int dns_parse_answer(const uint8_t *buf, int len, uint16_t qid, uint32_t *ip_out_be);

// Like dns_parse_answer, but additionally requires the response's question name
// to match `name` (case-insensitive, including compressed names).
int dns_parse_answer_for(const uint8_t *buf, int len, uint16_t qid,
                         const char *name, uint32_t *ip_out_be);

// Resolve `name` to an IPv4 address (network order) using the interface's
// configured DNS server (or 10.0.2.3 when none is set). Sends a UDP query via
// udp_bind/udp_send_to with timeout/retransmit, resolving the next hop via ARP
// first. SYNCHRONOUS: call from a task context. Returns 0 on success, negative
// on failure.
int dns_resolve(interface_def_t *iface, const char *name, uint32_t *ip_out_be);

#endif
