#include "oci/mock_oci_server.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/blob.hpp"
#include "duckdb/common/types/string_type.hpp"

#define CPPHTTPLIB_OPENSSL_SUPPORT
#include "httplib.hpp"

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>

#include <algorithm>
#include <ctime>
#include <map>
#include <mutex>
#include <regex>
#include <thread>

namespace httplib = duckdb_httplib_openssl;

namespace duckdb {

namespace {

constexpr int MAX_SKEW_SECONDS = 300;

EVP_PKEY *GenerateKey() {
	EVP_PKEY *key = EVP_RSA_gen(2048);
	if (!key) {
		throw InternalException("mock OCI server: cannot generate an RSA key");
	}
	return key;
}

string PrivateKeyToPEM(EVP_PKEY *key) {
	BIO *bio = BIO_new(BIO_s_mem());
	// PKCS#8, the form `openssl genpkey` writes and the OCI CLI accepts
	if (PEM_write_bio_PKCS8PrivateKey(bio, key, nullptr, nullptr, 0, nullptr, nullptr) != 1) {
		BIO_free(bio);
		throw InternalException("mock OCI server: cannot encode an RSA key");
	}
	char *data = nullptr;
	auto length = BIO_get_mem_data(bio, &data);
	string pem(data, static_cast<size_t>(length));
	BIO_free(bio);
	return pem;
}

//! The decoded bytes of a base64 string (empty when it is not valid base64)
string Base64Decode(const string &text) {
	string out;
	try {
		out.resize(Blob::FromBase64Size(string_t(text)));
		Blob::FromBase64(string_t(text), data_ptr_cast(&out[0]), out.size());
	} catch (std::exception &) {
		return string();
	}
	return out;
}

string UrlDecode(const string &value) {
	string out;
	for (size_t i = 0; i < value.size(); i++) {
		if (value[i] == '%' && i + 2 < value.size() && std::isxdigit(value[i + 1]) &&
		    std::isxdigit(value[i + 2])) {
			out += static_cast<char>(std::stoi(value.substr(i + 1, 2), nullptr, 16));
			i += 2;
		} else {
			out += value[i];
		}
	}
	return out;
}

//! Seconds since the epoch of an RFC 7231 date ("Sun, 13 Dec 2026 12:00:00 GMT"), or -1
time_t ParseHTTPDate(const string &date) {
	struct tm parts {};
	if (!strptime(date.c_str(), "%a, %d %b %Y %H:%M:%S GMT", &parts)) {
		return -1;
	}
	return timegm(&parts);
}

} // namespace

struct MockOCIServer::Impl {
	Impl(string ns_p, vector<string> key_ids_p, idx_t page_size_p)
	    : ns(std::move(ns_p)), key_ids(std::move(key_ids_p)), page_size(page_size_p), key(GenerateKey()) {
		private_pem = PrivateKeyToPEM(key);
		server.new_task_queue = [] { return new httplib::ThreadPool(16); };
		auto handler = [this](const httplib::Request &request, httplib::Response &response) {
			Handle(request, response);
		};
		server.Get(".*", handler);
		port = server.bind_to_any_port("127.0.0.1");
		if (port <= 0) {
			throw IOException("Failed to bind the mock OCI server");
		}
		thread = std::thread([this]() { server.listen_after_bind(); });
		server.wait_until_ready();
	}

	~Impl() {
		server.stop();
		if (thread.joinable()) {
			thread.join();
		}
		EVP_PKEY_free(key);
	}

	void Reply(const httplib::Request &request, httplib::Response &response, int status, const string &code,
	           const string &message) {
		response.status = status;
		response.set_content("{\"code\":\"" + code + "\",\"message\":\"" + message + "\"}", "application/json");
		Record(request, status);
	}

	void Record(const httplib::Request &request, int status) {
		lock_guard<mutex> guard(lock);
		requests.push_back({request.method, request.target, status});
	}

	//! True when the request carries a valid signature of the test principal; else answers 403 and false
	bool Authenticated(const httplib::Request &request, httplib::Response &response) {
		auto header = request.get_header_value("Authorization");
		if (header.rfind("Signature ", 0) != 0) {
			Reply(request, response, 403, "NotAuthenticated", "no signature");
			return false;
		}
		std::map<string, string> fields;
		std::regex field(R"re((\w+)="([^"]*)")re");
		for (auto it = std::sregex_iterator(header.begin(), header.end(), field); it != std::sregex_iterator(); ++it) {
			fields[(*it)[1]] = (*it)[2];
		}
		if (fields["algorithm"] != "rsa-sha256" || fields["version"] != "1") {
			Reply(request, response, 403, "NotAuthenticated", "unsupported algorithm");
			return false;
		}
		if (std::find(key_ids.begin(), key_ids.end(), fields["keyId"]) == key_ids.end()) {
			Reply(request, response, 403, "NotAuthenticated", "unknown keyId " + fields["keyId"]);
			return false;
		}
		if (fields["headers"] != "date (request-target) host") {
			Reply(request, response, 403, "NotAuthenticated", "unexpected signed headers " + fields["headers"]);
			return false;
		}
		auto date = request.get_header_value("date");
		auto when = ParseHTTPDate(date);
		if (when < 0) {
			Reply(request, response, 403, "NotAuthenticated", "bad date");
			return false;
		}
		if (std::abs(static_cast<long>(std::time(nullptr) - when)) > MAX_SKEW_SECONDS) {
			Reply(request, response, 403, "NotAuthenticated", "date too far from now");
			return false;
		}
		// Built here from the wire request, in the order `headers=` names
		auto method = StringUtil::Lower(request.method);
		auto signing = "date: " + date + "\n(request-target): " + method + " " + request.target +
		               "\nhost: " + request.get_header_value("host");
		auto signature = Base64Decode(fields["signature"]);
		EVP_MD_CTX *context = EVP_MD_CTX_new();
		bool valid = context && EVP_DigestVerifyInit(context, nullptr, EVP_sha256(), nullptr, key) == 1 &&
		             EVP_DigestVerify(context, reinterpret_cast<const unsigned char *>(signature.data()),
		                              signature.size(), reinterpret_cast<const unsigned char *>(signing.data()),
		                              signing.size()) == 1;
		EVP_MD_CTX_free(context);
		if (!valid) {
			Reply(request, response, 403, "NotAuthenticated", "the signature does not match");
			return false;
		}
		return true;
	}

	void Handle(const httplib::Request &request, httplib::Response &response) {
		if (!Authenticated(request, response)) {
			return;
		}
		// The target, not request.path: the target is what was signed, and the key inside it is still encoded
		auto path = request.target.substr(0, request.target.find('?'));
		std::smatch match;
		if (!std::regex_match(path, match, std::regex(R"(/n/([^/]+)/b/([^/]+)/o(?:/(.*))?)")) ||
		    UrlDecode(match[1]) != ns) {
			Reply(request, response, 404, "NamespaceNotFound", "no such namespace");
			return;
		}
		auto bucket = UrlDecode(match[2]);
		bool known;
		{
			lock_guard<mutex> guard(lock);
			known = buckets.find(bucket) != buckets.end();
		}
		if (!known) {
			Reply(request, response, 404, "BucketNotFound", "no bucket " + bucket);
			return;
		}
		if (!match[3].matched) {
			List(request, response, bucket);
		} else {
			Object(request, response, bucket, UrlDecode(match[3]));
		}
	}

	static string JSONString(const string &value) {
		string out = "\"";
		for (unsigned char c : value) {
			if (c == '"' || c == '\\') {
				out += '\\';
				out += static_cast<char>(c);
			} else if (c < 0x20) {
				char buffer[8];
				snprintf(buffer, sizeof(buffer), "\\u%04x", c);
				out += buffer;
			} else {
				out += static_cast<char>(c);
			}
		}
		return out + "\"";
	}

	void List(const httplib::Request &request, httplib::Response &response, const string &bucket) {
		auto prefix = request.has_param("prefix") ? request.get_param_value("prefix") : string();
		auto start = request.has_param("start") ? request.get_param_value("start") : string();
		auto limit = request.has_param("limit") ? std::stoul(request.get_param_value("limit")) : 1000UL;
		limit = std::min<unsigned long>(limit, page_size);
		vector<pair<string, idx_t>> keys;
		{
			lock_guard<mutex> guard(lock);
			for (auto &object : buckets[bucket]) { // a std::map: already sorted by key
				if (object.first.rfind(prefix, 0) == 0 && (start.empty() || object.first >= start)) {
					keys.emplace_back(object.first, object.second.size());
				}
			}
		}
		string body = "{\"objects\":[";
		for (idx_t i = 0; i < keys.size() && i < limit; i++) {
			body += string(i ? "," : "") + "{\"name\":" + JSONString(keys[i].first) +
			        ",\"size\":" + std::to_string(keys[i].second) +
			        ",\"timeModified\":\"2026-12-13T12:00:00.000Z\"}";
		}
		body += "],\"prefixes\":[]";
		if (keys.size() > limit) {
			body += ",\"nextStartWith\":" + JSONString(keys[limit].first);
		}
		body += "}";
		response.status = 200;
		response.set_content(body, "application/json");
		Record(request, 200);
	}

	void Object(const httplib::Request &request, httplib::Response &response, const string &bucket,
	            const string &name) {
		string data;
		bool found = false;
		{
			lock_guard<mutex> guard(lock);
			auto &objects = buckets[bucket];
			auto object = objects.find(name);
			found = object != objects.end();
			if (found) {
				data = object->second;
			}
		}
		if (!found) {
			Reply(request, response, 404, "ObjectNotFound", "no object " + name);
			return;
		}
		response.set_header("ETag", "\"" + std::to_string(std::hash<string> {}(name)) + "\"");
		response.set_header("Last-Modified", "Sun, 13 Dec 2026 12:00:00 GMT");
		response.set_header("Accept-Ranges", "bytes");
		// httplib turns a 200 into the 206 of a Range request itself (and answers 416 for an unsatisfiable one), so
		// the body is set whole; this only works out the status it will send, for the request log
		auto range = request.get_header_value("Range");
		int status = 200;
		if (!range.empty()) {
			std::smatch match;
			status = std::regex_match(range, match, std::regex(R"(bytes=(\d+)-(\d*))")) &&
			                 std::stoul(match[1]) < data.size()
			             ? 206
			             : 416;
		}
		response.status = 200;
		response.set_content(data, "application/octet-stream");
		Record(request, status);
	}

	const string ns;
	const vector<string> key_ids;
	const idx_t page_size;
	EVP_PKEY *key;
	string private_pem;

	httplib::Server server;
	std::thread thread;
	int port = 0;

	mutable mutex lock;
	std::map<string, std::map<string, string>> buckets;
	vector<MockOCIRequest> requests;
};

MockOCIServer::MockOCIServer(string ns, vector<string> key_ids, idx_t page_size)
    : impl(make_uniq<Impl>(std::move(ns), std::move(key_ids), page_size)) {
}

MockOCIServer::~MockOCIServer() = default;

string MockOCIServer::Endpoint() const {
	return "http://127.0.0.1:" + std::to_string(impl->port);
}

string MockOCIServer::PrivateKeyPEM() const {
	return impl->private_pem;
}

string MockOCIServer::NewPrivateKeyPEM() {
	EVP_PKEY *key = GenerateKey();
	auto pem = PrivateKeyToPEM(key);
	EVP_PKEY_free(key);
	return pem;
}

void MockOCIServer::Put(const string &bucket, const string &key, const string &data) {
	lock_guard<mutex> guard(impl->lock);
	impl->buckets[bucket][key] = data;
}

vector<MockOCIRequest> MockOCIServer::Requests() const {
	lock_guard<mutex> guard(impl->lock);
	return impl->requests;
}

idx_t MockOCIServer::Count(const string &method, const string &contains, int status) const {
	idx_t count = 0;
	for (auto &request : Requests()) {
		if (request.method == method && request.status == status &&
		    request.target.find(contains) != string::npos) {
			count++;
		}
	}
	return count;
}

} // namespace duckdb
