#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/common/unordered_map.hpp"

namespace duckdb {

struct MockOCIRequest {
	string method;
	//! The request target as it came off the wire (path and query, still percent-encoded)
	string target;
	int status = 0;
};

//! A stand-in for Oracle's Object Storage native API that checks every request the way OCI does: the HTTP signature
//! (draft-cavage-http-signatures-12, rsa-sha256 over `date`, `(request-target)` and `host`) against the public key of
//! the test principal, answering 403 NotAuthenticated when it does not hold. It verifies with its own reading of the
//! signing string, so the filesystem's signing is tested against an independent implementation, not against itself.
//!
//! Serves GET, HEAD and ranged GET of `/n/<namespace>/b/<bucket>/o/<url-encoded key>`, and lists a bucket as
//! `/n/<namespace>/b/<bucket>/o?prefix=&start=&limit=&fields=` with `nextStartWith` paging, `page_size` objects at a
//! time so that paging is exercised.
class MockOCIServer {
public:
	//! key_ids: the keyIds the server accepts (`tenancy/user/fingerprint`, or `ST$<token>`)
	MockOCIServer(string ns, vector<string> key_ids, idx_t page_size = 2);
	~MockOCIServer();

	MockOCIServer(const MockOCIServer &) = delete;
	MockOCIServer &operator=(const MockOCIServer &) = delete;

public:
	//! `http://127.0.0.1:<port>`
	string Endpoint() const;
	//! The private key (PKCS#8 PEM) of the principal the server accepts
	string PrivateKeyPEM() const;
	//! A private key (PKCS#8 PEM) of somebody else, which the server must refuse
	static string NewPrivateKeyPEM();
	void Put(const string &bucket, const string &key, const string &data);
	vector<MockOCIRequest> Requests() const;
	//! Requests whose method is `method`, whose target contains `contains` and whose status is `status`
	idx_t Count(const string &method, const string &contains, int status) const;

private:
	struct Impl;
	unique_ptr<Impl> impl;
};

} // namespace duckdb
