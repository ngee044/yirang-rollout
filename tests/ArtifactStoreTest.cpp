#include "PresignedDownload.h"
#include <gtest/gtest.h>

#include "TemporaryDirectory.h"

#include "ArtifactKey.h"
#include "AwsConfiguration.h"
#include "ReleaseManifest.h"
#include "S3ArtifactStore.h"

#include <aws/core/client/RetryStrategy.h>
#include <aws/s3/S3ClientConfiguration.h>
#include <aws/s3/S3EndpointProvider.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

using namespace Artifact;

namespace
{
	auto environment(const char* name) -> std::string
	{
		const char* value = std::getenv(name);

		return (value == nullptr) ? std::string() : std::string(value);
	}

	auto integration_options(void) -> StoreOptions
	{
		StoreOptions options;
		options.endpoint = environment("YIRANG_TEST_S3_ENDPOINT");
		options.bucket = environment("YIRANG_TEST_S3_BUCKET");
		options.access_key = environment("YIRANG_TEST_S3_ACCESS_KEY");
		options.secret_key = environment("YIRANG_TEST_S3_SECRET_KEY");

		if (options.access_key.empty())
		{
			options.access_key = "test";
			options.secret_key = "test";
		}

		if (options.bucket.empty())
		{
			options.bucket = "yirang-test";
		}

		return options;
	}

	auto initialise_aws_runtime(void) -> S3ArtifactStore
	{
		StoreOptions options;
		options.bucket = "yirang-test";
		options.endpoint = "http://127.0.0.1:1";

		return S3ArtifactStore(options);
	}

	auto resolve_endpoint(const std::string& endpoint) -> std::string
	{
		Aws::S3::S3ClientConfiguration configuration;
		configuration.region = "us-east-1";
		configuration.endpointOverride = endpoint.c_str();

		auto provider = Aws::MakeShared<Aws::S3::Endpoint::S3EndpointProvider>("yirang-test");
		provider->InitBuiltInParameters(configuration);

		Aws::Endpoint::EndpointParameters parameters;
		parameters.emplace_back(Aws::Endpoint::EndpointParameter("Bucket", Aws::String("yirang-test")));

		const auto outcome = provider->ResolveEndpoint(parameters);
		if (!outcome.IsSuccess())
		{
			return std::string();
		}

		return outcome.GetResult().GetURL().c_str();
	}

	using TemporaryTree = TestSupport::TemporaryDirectory;
}

TEST(ArtifactKeyTest, BuildsReleaseScopedKey)
{
	const auto key = make_object_key("rel_20260808_1", "bin/app.exe");

	ASSERT_TRUE(key.has_value()) << (key.has_value() ? "" : key.error());
	EXPECT_EQ(key.value(), "releases/rel_20260808_1/bin/app.exe");
}

TEST(ArtifactKeyTest, RejectsEmptyInput)
{
	EXPECT_FALSE(make_object_key("", "app.exe").has_value());
	EXPECT_FALSE(make_object_key("rel_1", "").has_value());
}

TEST(ArtifactKeyTest, RejectsSeparatorInReleaseId)
{
	EXPECT_FALSE(make_object_key("rel/1", "app.exe").has_value());
	EXPECT_FALSE(make_object_key("rel\\1", "app.exe").has_value());
}

TEST(ArtifactKeyTest, RejectsPathTraversal)
{
	const auto parent = make_object_key("rel_1", "../secret.txt");
	ASSERT_FALSE(parent.has_value());
	EXPECT_NE(parent.error().find(".."), std::string::npos);

	EXPECT_FALSE(make_object_key("rel_1", "bin/../../etc/passwd").has_value());
	EXPECT_FALSE(make_object_key("rel_1", "a/../b").has_value());
}

TEST(ArtifactKeyTest, RejectsAbsolutePath)
{
	EXPECT_FALSE(make_object_key("rel_1", "/etc/passwd").has_value());
	EXPECT_FALSE(make_object_key("rel_1", "C:/Windows/system32/app.exe").has_value());
}

TEST(ArtifactKeyTest, RejectsBackslashSeparator) { EXPECT_FALSE(make_object_key("rel_1", "bin\\app.exe").has_value()); }

TEST(ArtifactKeyTest, AllowsDotsInsideFileName)
{
	const auto key = make_object_key("rel_1", "app..v2.exe");

	ASSERT_TRUE(key.has_value()) << (key.has_value() ? "" : key.error());
	EXPECT_EQ(key.value(), "releases/rel_1/app..v2.exe");
}

TEST(ArtifactKeyTest, ValidateReleaseIdAndMakeObjectKeyShareOneRule)
{
	for (const auto* release_id : { "", ".", "..", "../neighbour", "rel/1", "rel\\1" })
	{
		const auto validated = validate_release_id(release_id);
		const auto key = make_object_key(release_id, "app.exe");

		ASSERT_FALSE(validated.has_value()) << release_id;
		ASSERT_FALSE(key.has_value()) << release_id;
		EXPECT_EQ(validated.error(), key.error()) << release_id;
	}

	EXPECT_TRUE(validate_release_id("rel_20260808_1").has_value());
}

TEST(ArtifactStoreTest, RejectsOperationsWithoutBucket)
{
	StoreOptions options;
	options.endpoint = "http://127.0.0.1:1";
	options.access_key = "test";
	options.secret_key = "test";

	S3ArtifactStore store(options);

	EXPECT_FALSE(store.presign("releases/rel_1/app.exe").has_value());
	EXPECT_FALSE(store.exists("releases/rel_1/app.exe").has_value());
}

TEST(ArtifactStoreTest, RejectsUploadOfMissingSource)
{
	TemporaryTree tree;

	StoreOptions options;
	options.bucket = "yirang-test";
	options.endpoint = "http://127.0.0.1:1";
	options.access_key = "test";
	options.secret_key = "test";

	S3ArtifactStore store(options);

	const auto result = store.upload("releases/rel_1/app.exe", tree.path("absent.exe"));

	ASSERT_FALSE(result.has_value());
	EXPECT_NE(result.error().find("not a regular file"), std::string::npos);
}

TEST(ArtifactStoreTest, RejectsNonPositivePresignExpiration)
{
	StoreOptions options;
	options.bucket = "yirang-test";
	options.endpoint = "http://127.0.0.1:1";
	options.presigned_url_expiration = std::chrono::seconds(0);

	S3ArtifactStore store(options);

	const auto result = store.presign("releases/rel_1/app.exe");

	ASSERT_FALSE(result.has_value());
	EXPECT_NE(result.error().find("expiration"), std::string::npos);
}

TEST(ArtifactStoreIntegrationTest, RoundTripPreservesContent)
{
	if (environment("YIRANG_TEST_S3_ENDPOINT").empty())
	{
		GTEST_SKIP() << "YIRANG_TEST_S3_ENDPOINT 가 없어 건너뜁니다 (tests/e2e/run_integration.sh 로 실행)";
	}

	TemporaryTree tree;
	const auto source = tree.write("app.exe", "yirang-rollout artifact payload");
	const auto expected = Release::ReleaseManifest::file_sha256(source);
	ASSERT_TRUE(expected.has_value());

	S3ArtifactStore store(integration_options());

	const auto key = make_object_key("rel_integration", "app.exe");
	ASSERT_TRUE(key.has_value());

	const auto uploaded = store.upload(key.value(), source);
	ASSERT_TRUE(uploaded.has_value()) << (uploaded.has_value() ? "" : uploaded.error());

	const auto present = store.exists(key.value());
	ASSERT_TRUE(present.has_value()) << (present.has_value() ? "" : present.error());
	EXPECT_TRUE(present.value());

	const auto url = store.presign(key.value());
	ASSERT_TRUE(url.has_value()) << (url.has_value() ? "" : url.error());
	EXPECT_NE(url.value().find(key.value()), std::string::npos);

	const auto destination = tree.path("downloaded/app.exe");
	const auto downloaded = store.download(key.value(), destination);
	ASSERT_TRUE(downloaded.has_value()) << (downloaded.has_value() ? "" : downloaded.error());

	const auto actual = Release::ReleaseManifest::file_sha256(destination);
	ASSERT_TRUE(actual.has_value());
	EXPECT_EQ(actual.value(), expected.value());
}

TEST(ArtifactStoreTest, TlsVerificationIsOptOutOnly)
{
	StoreOptions options;

	EXPECT_FALSE(options.allow_insecure_tls);

	options.bucket = "yirang-test";
	options.endpoint = "https://storage.internal:9000";
	options.allow_insecure_tls = true;

	const S3ArtifactStore store(options);

	EXPECT_TRUE(store.options().allow_insecure_tls);
}

TEST(ArtifactStoreTest, PlainHttpEndpointStaysPlainHttp)
{
	const auto runtime = initialise_aws_runtime();

	EXPECT_TRUE(resolve_endpoint("http://127.0.0.1:4566").starts_with("http://")) << resolve_endpoint("http://127.0.0.1:4566");
}

TEST(ArtifactStoreTest, EndpointSchemeDecidesTransport)
{
	const auto runtime = initialise_aws_runtime();

	EXPECT_TRUE(resolve_endpoint("https://account.r2.cloudflarestorage.com").starts_with("https://")) << resolve_endpoint("https://account.r2.cloudflarestorage.com");

	EXPECT_TRUE(resolve_endpoint("storage.internal:9000").starts_with("https://")) << resolve_endpoint("storage.internal:9000");
}

TEST(ArtifactStoreTest, SharedAwsConfigurationLimitsTransientRetriesAndRequiresTlsOptIn)
{
	const auto secure = AwsRuntime::configuration("eu-central-1", "https://s3.test", false);
	EXPECT_TRUE(secure.verifySSL);
	EXPECT_EQ(secure.region, "eu-central-1");
	EXPECT_EQ(secure.endpointOverride, "https://s3.test");
	ASSERT_NE(secure.retryStrategy, nullptr);
	EXPECT_STREQ(secure.retryStrategy->GetStrategyName(), "standard");
	EXPECT_EQ(secure.retryStrategy->GetMaxAttempts(), 3);
	EXPECT_FALSE(AwsRuntime::configuration("eu-central-1", "https://s3.test", true).verifySSL);
}

TEST(PresignedDownloadTest, RejectsExpiredUrlsWithoutExposingSecrets)
{
	Artifact::StoreOptions options;
	options.bucket = "test-bucket";
	Artifact::PresignedDownload store(options);
	auto result = store.download("releases/v1/app",
								 "https://test-bucket.s3.amazonaws.com/releases/v1/app?X-Amz-Date=20000101T000000Z&X-Amz-Expires=60&X-Amz-Signature=private", "");
	ASSERT_FALSE(result.has_value());
	EXPECT_TRUE(result.error().permanent);
	EXPECT_TRUE(result.error().message.contains("expired"));
	EXPECT_FALSE(result.error().message.contains("private"));
}

TEST(PresignedDownloadTest, RejectsUnsignedOrUnexpectedStoreBeforeTransfer)
{
	Artifact::StoreOptions options;
	options.bucket = "test-bucket";
	options.endpoint = "https://store.example";
	Artifact::PresignedDownload store(options);
	for (const auto* url :
		 { "https://store.example/test-bucket/releases/v1/app", "http://store.example/test-bucket/releases/v1/app",
		   "https://store.example:8443/test-bucket/releases/v1/app", "https://store.example/bad/releases/v1/app", "https://store.example/test-bucket/releases/v2/app",
		   "https://other.example/test-bucket/releases/v1/app", "https://user@store.example/test-bucket/releases/v1/app" })
	{
		auto result = store.download("releases/v1/app", url, "");
		ASSERT_FALSE(result.has_value());
		EXPECT_TRUE(result.error().permanent);
	}
}
