#include "catch.hpp"

#include "http/http_test_helper.hpp"
#include "oci/mock_oci_server.hpp"
#include "oci/ocifs.hpp"

#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/blob.hpp"
#include "duckdb/common/types/string_type.hpp"

#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace duckdb {

namespace {

const char *const API_KEY_ID = "ocid1.tenancy.test/ocid1.user.test/aa:bb:cc";
const char *const TOKEN = "tok-123";

void WriteFile(const std::filesystem::path &path, const string &contents) {
	std::ofstream out(path, std::ios::binary);
	out << contents;
}

string ReadFileBytes(const std::filesystem::path &path) {
	std::ifstream in(path, std::ios::binary);
	std::ostringstream contents;
	contents << in.rdbuf();
	return contents.str();
}

//! Sets an environment variable for one test and restores it after
class EnvGuard {
public:
	EnvGuard(const string &name_p, const string &value) : name(name_p) {
		auto old = std::getenv(name.c_str());
		had_old = old != nullptr;
		if (had_old) {
			old_value = old;
		}
		setenv(name.c_str(), value.c_str(), 1);
	}
	~EnvGuard() {
		if (had_old) {
			setenv(name.c_str(), old_value.c_str(), 1);
		} else {
			unsetenv(name.c_str());
		}
	}

private:
	string name;
	string old_value;
	bool had_old = false;
};

//! A DuckDB config that allows unsigned extensions, so the shipped file can be loaded. A base class because the
//! config must exist before the database that takes it.
struct UnsignedConfig {
	UnsignedConfig() {
		config.SetOptionByName("allow_unsigned_extensions", Value::BOOLEAN(true));
	}
	DBConfig config;
};

//! A mock OCI server holding the fixtures, the key and profile files that sign for it, and a DuckDB with the
//! extension loaded: the one linked into this binary, or, when OCI_SHIPPED_EXTENSION names a file, that loadable
//! extension, which is the artifact the release ships (CI runs the tests both ways, the second on the unpacked
//! .gz, which is how a user gets it: a bad file name or a bad gzip fails to load here)
struct OCIFixture : UnsignedConfig {
	OCIFixture() : server("ns", {API_KEY_ID, string("ST$") + TOKEN}), db(nullptr, &config), con(db) {
		dir = std::filesystem::temp_directory_path() / ("oci_test_" + std::to_string(std::time(nullptr)) + "_" +
		                                                   std::to_string(reinterpret_cast<uintptr_t>(this)));
		std::filesystem::create_directories(dir);
		key_file = dir / "key.pem";
		wrong_key_file = dir / "wrong.pem";
		token_file = dir / "token";
		profile_file = dir / "config";
		WriteFile(key_file, server.PrivateKeyPEM());
		WriteFile(wrong_key_file, MockOCIServer::NewPrivateKeyPEM());
		WriteFile(token_file, string(TOKEN) + "\n");
		WriteFile(profile_file, "[DEFAULT]\ntenancy=ocid1.tenancy.test\nuser=ocid1.user.test\nfingerprint=aa:bb:cc\n"
		                        "key_file=" + key_file.string() + "\nregion=us-test-1\n\n"
		                        "[SESSION]\ntenancy=ocid1.tenancy.test\nfingerprint=aa:bb:cc\nkey_file=" +
		                            key_file.string() + "\nsecurity_token_file=" + token_file.string() +
		                            "\nregion=us-test-1\n");
		auto shipped = std::getenv("OCI_SHIPPED_EXTENSION");
		if (shipped && *shipped) {
			Ok("LOAD '" + string(shipped) + "'");
		} else {
			HTTPTestHelper::LoadExtension(db);
		}
		AddFixtures();
	}

	~OCIFixture() {
		std::error_code ignored;
		std::filesystem::remove_all(dir, ignored);
	}

	void AddFixtures() {
		server.Put("bkt", "data/people.csv", "id,name\n1,ada\n2,grace\n3,edsger\n");
		server.Put("bkt", "weird/a b+c \xC3\xA9&=%.csv", "x\n41\n");
		struct Log {
			const char *service;
			int day, hour, value;
		};
		for (auto &log : vector<Log> {{"svc-a", 13, 22, 1}, {"svc-a", 13, 23, 2}, {"svc-b", 13, 22, 3},
		                              {"svc-a", 12, 22, 4}}) {
			server.Put("bkt", StringUtil::Format("logs/%s/year=2026/month=12/day=%d/hour=%d/logs_%d.json.gz",
			                                     log.service, log.day, log.hour, log.value),
			           Gzip(StringUtil::Format("{\"v\": %d}\n", log.value)));
		}
		// Big enough that DuckDB reads it with ranged requests, not one download
		auto parquet = dir / "numbers.parquet";
		Ok("COPY (SELECT range AS i, repeat('x', 40) AS s FROM range(300000)) TO '" + parquet.string() +
		   "' (FORMAT parquet, ROW_GROUP_SIZE 20000)");
		auto bytes = ReadFileBytes(parquet);
		INFO(parquet.string());
		REQUIRE(bytes.size() > 100000);
		server.Put("bkt", "data/numbers.parquet", bytes);
	}

	//! gzip through DuckDB itself, so no zlib is needed here
	string Gzip(const string &text) {
		auto plain = dir / "plain.txt";
		auto packed = dir / "packed.gz";
		WriteFile(plain, text);
		Ok("COPY (SELECT content FROM read_text('" + plain.string() + "')) TO '" + packed.string() +
		   "' (FORMAT csv, HEADER false, QUOTE '', ESCAPE '', COMPRESSION gzip)");
		return ReadFileBytes(packed);
	}

	string ApiKeySecret(const string &key = string()) const {
		return "CREATE SECRET (TYPE oci, PROVIDER config, TENANCY 'ocid1.tenancy.test', USER 'ocid1.user.test', "
		       "FINGERPRINT 'aa:bb:cc', KEY_FILE '" +
		       (key.empty() ? key_file.string() : key) + "', REGION 'us-test-1', NAMESPACE 'ns', ENDPOINT '" +
		       server.Endpoint() + "')";
	}

	string ProfileSecret(const string &profile) const {
		return "CREATE OR REPLACE SECRET (TYPE oci, PROFILE '" + profile + "', CONFIG_FILE '" + profile_file.string() +
		       "', NAMESPACE 'ns', ENDPOINT '" + server.Endpoint() + "')";
	}

	struct Outcome {
		//! The error, or empty when the statement succeeded
		string error;
		//! The first row, comma-separated, NULL empty
		string row;
	};

	//! Runs a statement to its first chunk: an error can come with the query or only when the data is fetched
	Outcome Run(const string &sql) {
		Outcome outcome;
		auto result = con.Query(sql);
		if (result->HasError()) {
			outcome.error = result->GetError();
			return outcome;
		}
		unique_ptr<DataChunk> chunk;
		ErrorData error;
		if (!result->TryFetchOrError(chunk, error)) {
			outcome.error = error.HasError() ? error.Message() : result->GetError();
			return outcome;
		}
		if (chunk && chunk->size() > 0) {
			for (idx_t column = 0; column < chunk->ColumnCount(); column++) {
				auto value = chunk->GetValue(column, 0);
				outcome.row += (column ? "," : "") + (value.IsNull() ? string() : value.ToString());
			}
		}
		return outcome;
	}

	string RequestLog() const {
		string log = "requests the server saw:";
		for (auto &request : server.Requests()) {
			log += "\n  " + request.method + " " + request.target + " -> " + std::to_string(request.status);
		}
		return log;
	}

	void Ok(const string &sql) {
		auto outcome = Run(sql);
		INFO(sql);
		INFO(outcome.error);
		REQUIRE(outcome.error.empty());
	}

	string Row(const string &sql) {
		auto outcome = Run(sql);
		INFO(sql);
		INFO(outcome.error);
		INFO(RequestLog());
		REQUIRE(outcome.error.empty());
		return outcome.row;
	}

	string Error(const string &sql) {
		auto outcome = Run(sql);
		INFO(sql);
		REQUIRE(!outcome.error.empty());
		return outcome.error;
	}

	MockOCIServer server;
	DuckDB db;
	Connection con;
	std::filesystem::path dir, key_file, wrong_key_file, token_file, profile_file;
};

} // namespace

//===--------------------------------------------------------------------===//
// Pieces that need no server
//===--------------------------------------------------------------------===//
TEST_CASE("oci urls split into bucket and key", "[oci]") {
	auto url = OCIFileSystem::ParseUrl("oci://bkt/a/b c.csv");
	CHECK(url.bucket == "bkt");
	CHECK(url.key == "a/b c.csv");
	CHECK(OCIFileSystem::ParseUrl("oci://bkt").key.empty());
	REQUIRE_THROWS_AS(OCIFileSystem::ParseUrl("oci:///key"), IOException);
}

TEST_CASE("oci keys are percent-encoded, including slashes", "[oci]") {
	CHECK(OCIAuth::UrlEncode("AZaz09-_.~") == "AZaz09-_.~");
	CHECK(OCIAuth::UrlEncode("a b/c+d&e=f%") == "a%20b%2Fc%2Bd%26e%3Df%25");
	CHECK(OCIAuth::UrlEncode("\xC3\xA9") == "%C3%A9");

	OCICredentials credentials;
	credentials.ns = "tnoff";
	credentials.endpoint = "http://host:1";
	CHECK(OCIFileSystem::ObjectUrl(credentials, "bkt", "dir/a b") == "http://host:1/n/tnoff/b/bkt/o/dir%2Fa%20b");
	CHECK(OCIFileSystem::ListUrl(credentials, "bkt", "logs/", "") ==
	      "http://host:1/n/tnoff/b/bkt/o?fields=name%2Csize%2Cetag%2CtimeModified&limit=1000&prefix=logs%2F");
	CHECK(OCIFileSystem::ListUrl(credentials, "bkt", "", "next key") ==
	      "http://host:1/n/tnoff/b/bkt/o?fields=name%2Csize%2Cetag%2CtimeModified&limit=1000&start=next%20key");
	credentials.endpoint.clear();
	credentials.region = "us-sanjose-1";
	CHECK(credentials.Endpoint() == "https://objectstorage.us-sanjose-1.oraclecloud.com");
}

TEST_CASE("the request date is an IMF-fixdate in GMT", "[oci]") {
	CHECK(OCIAuth::HTTPDate(784111777) == "Sun, 06 Nov 1994 08:49:37 GMT");
}

TEST_CASE("the signing string is date, request-target and host", "[oci]") {
	CHECK(OCIAuth::SigningString("GET", "https://objectstorage.us-sanjose-1.oraclecloud.com/n/ns/b/bkt/o/k%2Fv?x=1",
	                             "Sun, 06 Nov 1994 08:49:37 GMT") ==
	      "date: Sun, 06 Nov 1994 08:49:37 GMT\n(request-target): get /n/ns/b/bkt/o/k%2Fv?x=1\n"
	      "host: objectstorage.us-sanjose-1.oraclecloud.com");
	CHECK(OCIAuth::SigningString("HEAD", "http://127.0.0.1:8765/n/ns", "d") ==
	      "date: d\n(request-target): head /n/ns\nhost: 127.0.0.1:8765");
	CHECK(OCIAuth::Authorization("t/u/f", "SIG") ==
	      "Signature algorithm=\"rsa-sha256\",headers=\"date (request-target) host\",keyId=\"t/u/f\","
	      "signature=\"SIG\",version=\"1\"");
}

TEST_CASE("a key file that is not a private key is named as such", "[oci]") {
	REQUIRE_THROWS_WITH(OCIAuth::SignData("not a key", "data"), Catch::Contains("PEM private key"));
}

TEST_CASE("a config file profile is read by name", "[oci]") {
	const string config = "# comment\n[DEFAULT]\nuser = u1\nregion=r1\n\n[OTHER]\nuser=u2\n  key_file = ~/k.pem  \n";
	auto other = OCIAuth::ParseProfile(config, "OTHER");
	CHECK(other.at("user") == "u2");
	CHECK(other.at("key_file") == "~/k.pem");
	CHECK(other.count("region") == 0);
	CHECK(OCIAuth::ParseProfile(config, "DEFAULT").at("region") == "r1");
	CHECK(OCIAuth::ParseProfile(config, "NOPE").empty());
}

TEST_CASE("a listing page yields its keys and where the next starts", "[oci]") {
	vector<string> keys;
	string next;
	OCIFileSystem::ParseListPage(R"({"objects":[{"name":"a\"b","size":1},{"name":"c/d"}],"nextStartWith":"e"})", keys,
	                             next);
	CHECK(keys == vector<string> {"a\"b", "c/d"});
	CHECK(next == "e");
	keys.clear();
	OCIFileSystem::ParseListPage(R"({"objects":[],"prefixes":[]})", keys, next);
	CHECK(keys.empty());
	CHECK(next.empty());
	REQUIRE_THROWS_AS(OCIFileSystem::ParseListPage(R"({"objects":[{"size":1}]})", keys, next), IOException);
	REQUIRE_THROWS_AS(OCIFileSystem::ParseListPage("[1]", keys, next), IOException);
}

TEST_CASE("globs match segment-wise; ** crosses directories", "[oci]") {
	CHECK(OCIFileSystem::MatchKey("logs/svc/year=2026/a.json", "logs/*/year=2026/*.json"));
	CHECK_FALSE(OCIFileSystem::MatchKey("logs/svc/x/year=2026/a.json", "logs/*/year=2026/*.json"));
	CHECK(OCIFileSystem::MatchKey("logs/svc/x/year=2026/a.json", "logs/**/a.json"));
	CHECK_FALSE(OCIFileSystem::MatchKey("logs/a.json", "other/*.json"));
}

//===--------------------------------------------------------------------===//
// Against the mock server, which verifies every signature
//===--------------------------------------------------------------------===//
TEST_CASE("an API key secret reads a csv", "[oci]") {
	OCIFixture f;
	f.Ok(f.ApiKeySecret());
	CHECK(f.Row("SELECT count(*), max(name) FROM read_csv('oci://bkt/data/people.csv')") == "3,grace");
}

TEST_CASE("a key with spaces, plus, unicode and reserved characters", "[oci]") {
	OCIFixture f;
	f.Ok(f.ApiKeySecret());
	CHECK(f.Row("SELECT x FROM read_csv('oci://bkt/weird/a b+c \xC3\xA9&=%.csv')") == "41");
}

TEST_CASE("parquet is read with ranged requests", "[oci]") {
	OCIFixture f;
	f.Ok(f.ApiKeySecret());
	CHECK(f.Row("SELECT count(*), sum(i) FROM read_parquet('oci://bkt/data/numbers.parquet')") ==
	      "300000,44999850000");
	CHECK(f.server.Count("GET", "numbers.parquet", 206) > 0);
}

TEST_CASE("a glob crosses listing pages and matches segment-wise", "[oci]") {
	OCIFixture f;
	f.Ok(f.ApiKeySecret());
	CHECK(f.Row("SELECT count(*) FROM glob('oci://bkt/logs/*/year=2026/month=12/day=13/*/*.json.gz')") == "3");
	CHECK(f.Row("SELECT count(*) FROM glob('oci://bkt/logs/**/*.json.gz')") == "4");
	// The server pages two objects at a time, so more than one listing request was needed
	CHECK(f.server.Count("GET", "?fields=", 200) > 1);
}

TEST_CASE("hive partitions come from a globbed layout like the archiver's", "[oci]") {
	OCIFixture f;
	f.Ok(f.ApiKeySecret());
	CHECK(f.Row("SELECT sum(v), count(*) FROM read_json('oci://bkt/logs/*/year=*/month=*/day=*/hour=*/*.json.gz', "
	            "hive_partitioning=true, columns={v: 'INTEGER'}) WHERE day = 13") == "6,3");
}

TEST_CASE("credential_chain reads an API key profile and a session token profile", "[oci]") {
	OCIFixture f;
	f.Ok(f.ProfileSecret("DEFAULT"));
	CHECK(f.Row("SELECT count(*) FROM read_csv('oci://bkt/data/people.csv')") == "3");
	f.Ok(f.ProfileSecret("SESSION"));
	CHECK(f.Row("SELECT count(*) FROM read_csv('oci://bkt/data/people.csv')") == "3");
}

TEST_CASE("without a secret the default profile and OCI_* variables are used", "[oci]") {
	OCIFixture f;
	EnvGuard config("OCI_CONFIG_FILE", f.profile_file.string());
	EnvGuard ns("OCI_NAMESPACE", "ns");
	EnvGuard endpoint("OCI_ENDPOINT_URL", f.server.Endpoint());
	CHECK(f.Row("SELECT count(*) FROM read_csv('oci://bkt/data/people.csv')") == "3");
}

TEST_CASE("a signature from the wrong key is refused", "[oci]") {
	OCIFixture f;
	f.Ok(f.ApiKeySecret(f.wrong_key_file.string()));
	CHECK_THAT(f.Error("SELECT count(*) FROM read_csv('oci://bkt/data/people.csv')"), Catch::Contains("403"));
}

TEST_CASE("missing credentials say what is missing", "[oci]") {
	OCIFixture f;
	EnvGuard config("OCI_CONFIG_FILE", (f.dir / "absent").string());
	EnvGuard ns("OCI_NAMESPACE", "");
	EnvGuard region("OCI_REGION", "");
	CHECK_THAT(f.Error("SELECT count(*) FROM read_csv('oci://bkt/data/people.csv')"), Catch::Contains("missing"));
}

TEST_CASE("a missing object is a 404", "[oci]") {
	OCIFixture f;
	f.Ok(f.ApiKeySecret());
	CHECK_THAT(f.Error("SELECT * FROM read_csv('oci://bkt/data/nope.csv')"), Catch::Contains("404"));
}

TEST_CASE("writing is refused", "[oci]") {
	OCIFixture f;
	f.Ok(f.ApiKeySecret());
	// DuckDB asks the filesystem for DirectoryExists before it writes, which no read-only httpfs filesystem
	// (http://, hf://) implements, so the generic "not implemented" is what a write says
	CHECK_THAT(f.Error("COPY (SELECT 1 AS a) TO 'oci://bkt/out.csv'"), Catch::Contains("implemented"));
}

TEST_CASE("an unknown profile is named", "[oci]") {
	OCIFixture f;
	CHECK_THAT(f.Error("CREATE SECRET (TYPE oci, PROFILE 'NOPE', CONFIG_FILE '" + f.profile_file.string() +
	                   "', NAMESPACE 'ns')"),
	           Catch::Contains("no profile [NOPE]"));
}

} // namespace duckdb
