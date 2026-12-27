#include <gtest/gtest.h>

#include "TemporaryDirectory.h"
#include "DirectorySwap.h"
#include "FileSync.h"
#include "ReleasePath.h"

#include "ReleaseInstaller.h"

#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

using namespace Install;

namespace
{
	class TemporaryTree : public TestSupport::TemporaryDirectory
	{
	public:
		TemporaryTree(void) { std::filesystem::create_directories(root() / "service"); }
		auto service_root(void) const -> std::string { return (root() / "service").string(); }

		auto stage(const std::string& release_id, const std::string& relative, const std::string& content) const -> std::string
		{
			const auto path = root() / "cache" / release_id / relative;
			std::filesystem::create_directories(path.parent_path());

			std::ofstream stream(path, std::ios::binary);
			stream << content;
			stream.close();

			return (root() / "cache" / release_id).string();
		}

		auto cache_directory(const std::string& release_id) const -> std::string { return (root() / "cache" / release_id).string(); }
	};

	auto make_installer(const TemporaryTree& tree, int keep = 2) -> ReleaseInstaller
	{
		InstallOptions options;
		options.service_root = tree.service_root();
		options.keep_previous_releases = keep;

		return ReleaseInstaller(options);
	}

	auto read_file(const std::string& path) -> std::string
	{
		std::ifstream stream(path, std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
	}

	auto retired_directory(const ReleaseInstaller& installer, const std::string& release_id) -> std::filesystem::path
	{
		return std::filesystem::path(installer.release_directory(release_id)).parent_path() / (".retired-" + release_id);
	}

	using TestSupport::deletion_is_enforced;
}

TEST(ReleaseInstallerTest, InstallPlacesEveryFileUnderTheReleaseDirectory)
{
	TemporaryTree tree;
	tree.stage("rel_1", "app.exe", "binary");
	tree.stage("rel_1", "bin/helper.dll", "helper");
	auto installer = make_installer(tree);

	const auto installed = installer.install("rel_1", tree.cache_directory("rel_1"));
	ASSERT_TRUE(installed.has_value()) << (installed.has_value() ? "" : installed.error());

	const auto target = std::filesystem::path(installer.release_directory("rel_1"));
	EXPECT_EQ(read_file((target / "app.exe").string()), "binary");
	EXPECT_EQ(read_file((target / "bin" / "helper.dll").string()), "helper");
}

TEST(ReleaseInstallerTest, InstallLeavesNothingBehindWhenTheSourceIsMissing)
{
	TemporaryTree tree;
	auto installer = make_installer(tree);

	const auto installed = installer.install("rel_absent", tree.cache_directory("rel_absent"));

	ASSERT_FALSE(installed.has_value());
	EXPECT_FALSE(std::filesystem::exists(installer.release_directory("rel_absent")));

	for (const auto& entry : std::filesystem::directory_iterator(std::filesystem::path(tree.service_root())))
	{
		EXPECT_EQ(entry.path().filename().string().rfind(".staging-", 0), std::string::npos) << entry.path().string();
	}
}

TEST(ReleaseInstallerTest, InstallRejectsPathReferenceReleaseId)
{
	TemporaryTree tree;
	auto installer = make_installer(tree);

	for (const auto& release_id : { "", ".", "..", "a/b", "a\\b" })
	{
		const auto installed = installer.install(release_id, tree.cache_directory("rel_1"));

		ASSERT_FALSE(installed.has_value()) << release_id;
	}
}

TEST(ReleaseInstallerTest, InstallRejectsAnEmptyRelease)
{
	TemporaryTree tree;
	std::filesystem::create_directories(tree.cache_directory("rel_empty"));
	auto installer = make_installer(tree);

	const auto installed = installer.install("rel_empty", tree.cache_directory("rel_empty"));

	ASSERT_FALSE(installed.has_value());
	EXPECT_NE(installed.error().find("no files"), std::string::npos);
}

TEST(ReleaseInstallerTest, ReinstallReplacesTheReleaseContent)
{
	TemporaryTree tree;
	tree.stage("rel_1", "app.exe", "first");
	auto installer = make_installer(tree);

	ASSERT_TRUE(installer.install("rel_1", tree.cache_directory("rel_1")).has_value());

	tree.stage("rel_1", "app.exe", "second");
	ASSERT_TRUE(installer.install("rel_1", tree.cache_directory("rel_1")).has_value());

	EXPECT_EQ(read_file((std::filesystem::path(installer.release_directory("rel_1")) / "app.exe").string()), "second");
}

TEST(ReleaseInstallerTest, ActivateRecordsTheActiveAndPreviousRelease)
{
	TemporaryTree tree;
	tree.stage("rel_1", "app.exe", "one");
	tree.stage("rel_2", "app.exe", "two");
	auto installer = make_installer(tree);

	ASSERT_TRUE(installer.install("rel_1", tree.cache_directory("rel_1")).has_value());
	ASSERT_TRUE(installer.install("rel_2", tree.cache_directory("rel_2")).has_value());

	ASSERT_TRUE(installer.activate("rel_1").has_value());
	auto first = installer.state();
	ASSERT_TRUE(first.has_value());
	EXPECT_EQ(first.value().active, "rel_1");
	EXPECT_TRUE(first.value().previous.empty());
	EXPECT_FALSE(first.value().updated_at.empty());

	ASSERT_TRUE(installer.activate("rel_2").has_value());
	auto second = installer.state();
	ASSERT_TRUE(second.has_value());
	EXPECT_EQ(second.value().active, "rel_2");
	EXPECT_EQ(second.value().previous, "rel_1");
}

TEST(ReleaseInstallerTest, ReactivatingTheSameReleaseKeepsTheRollbackTarget)
{
	TemporaryTree tree;
	tree.stage("rel_1", "app.exe", "one");
	tree.stage("rel_2", "app.exe", "two");
	auto installer = make_installer(tree);

	ASSERT_TRUE(installer.install("rel_1", tree.cache_directory("rel_1")).has_value());
	ASSERT_TRUE(installer.install("rel_2", tree.cache_directory("rel_2")).has_value());
	ASSERT_TRUE(installer.activate("rel_1").has_value());
	ASSERT_TRUE(installer.activate("rel_2").has_value());
	ASSERT_TRUE(installer.activate("rel_2").has_value());

	auto state = installer.state();
	ASSERT_TRUE(state.has_value());
	EXPECT_EQ(state.value().active, "rel_2");
	EXPECT_EQ(state.value().previous, "rel_1");
}

TEST(ReleaseInstallerTest, ActivateRefusesAReleaseThatIsNotInstalled)
{
	TemporaryTree tree;
	auto installer = make_installer(tree);

	const auto activated = installer.activate("rel_absent");

	ASSERT_FALSE(activated.has_value());
	EXPECT_NE(activated.error().find("not installed"), std::string::npos);
}

TEST(ReleaseInstallerTest, RollbackReturnsToThePreviousReleaseAndCanGoBackAgain)
{
	TemporaryTree tree;
	tree.stage("rel_1", "app.exe", "one");
	tree.stage("rel_2", "app.exe", "two");
	auto installer = make_installer(tree);

	ASSERT_TRUE(installer.install("rel_1", tree.cache_directory("rel_1")).has_value());
	ASSERT_TRUE(installer.install("rel_2", tree.cache_directory("rel_2")).has_value());
	ASSERT_TRUE(installer.activate("rel_1").has_value());
	ASSERT_TRUE(installer.activate("rel_2").has_value());

	auto reverted = installer.rollback();
	ASSERT_TRUE(reverted.has_value()) << (reverted.has_value() ? "" : reverted.error());
	EXPECT_EQ(reverted.value(), "rel_1");

	auto state = installer.state();
	ASSERT_TRUE(state.has_value());
	EXPECT_EQ(state.value().active, "rel_1");
	EXPECT_EQ(state.value().previous, "rel_2");

	auto again = installer.rollback();
	ASSERT_TRUE(again.has_value());
	EXPECT_EQ(again.value(), "rel_2");
}

TEST(ReleaseInstallerTest, RollbackFailsWhenThereIsNoPreviousRelease)
{
	TemporaryTree tree;
	tree.stage("rel_1", "app.exe", "one");
	auto installer = make_installer(tree);

	ASSERT_TRUE(installer.install("rel_1", tree.cache_directory("rel_1")).has_value());
	ASSERT_TRUE(installer.activate("rel_1").has_value());

	const auto reverted = installer.rollback();

	ASSERT_FALSE(reverted.has_value());
	EXPECT_NE(reverted.error().find("no previous release"), std::string::npos);
}

TEST(ReleaseInstallerTest, PruneKeepsActiveAndPreviousBeyondTheKeepCount)
{
	TemporaryTree tree;
	auto installer = make_installer(tree, 1);

	for (const auto& release_id : { "rel_1", "rel_2", "rel_3", "rel_4" })
	{
		tree.stage(release_id, "app.exe", release_id);
		ASSERT_TRUE(installer.install(release_id, tree.cache_directory(release_id)).has_value()) << release_id;

		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}

	ASSERT_TRUE(installer.activate("rel_3").has_value());
	ASSERT_TRUE(installer.activate("rel_4").has_value());

	auto removed = installer.prune();
	ASSERT_TRUE(removed.has_value()) << (removed.has_value() ? "" : removed.error());
	EXPECT_EQ(removed.value(), 1u);

	EXPECT_TRUE(std::filesystem::exists(installer.release_directory("rel_4")));
	EXPECT_TRUE(std::filesystem::exists(installer.release_directory("rel_3")));
	EXPECT_TRUE(std::filesystem::exists(installer.release_directory("rel_2")));
	EXPECT_FALSE(std::filesystem::exists(installer.release_directory("rel_1")));
}

TEST(ReleaseInstallerTest, StateIsEmptyBeforeAnythingIsActivated)
{
	TemporaryTree tree;
	auto installer = make_installer(tree);

	auto state = installer.state();

	ASSERT_TRUE(state.has_value());
	EXPECT_TRUE(state.value().active.empty());
	EXPECT_TRUE(state.value().previous.empty());
}

TEST(ReleaseInstallerTest, InstalledIgnoresStagingDirectories)
{
	TemporaryTree tree;
	tree.stage("rel_1", "app.exe", "one");
	auto installer = make_installer(tree);

	ASSERT_TRUE(installer.install("rel_1", tree.cache_directory("rel_1")).has_value());
	std::filesystem::create_directories(std::filesystem::path(tree.service_root()) / "releases" / ".staging-rel_9");

	auto releases = installer.installed();

	ASSERT_TRUE(releases.has_value());
	ASSERT_EQ(releases.value().size(), 1u);
	EXPECT_EQ(releases.value().at(0), "rel_1");
}

TEST(ReleaseInstallerTest, ReinstallReplacesAReleaseWhoseFilesCannotBeDeleted)
{
	if (!deletion_is_enforced())
	{
		GTEST_SKIP() << "this filesystem does not enforce directory write permission";
	}

	TemporaryTree tree;
	tree.stage("rel_1", "app.exe", "first");
	auto installer = make_installer(tree);

	ASSERT_TRUE(installer.install("rel_1", tree.cache_directory("rel_1")).has_value());

	const auto target = std::filesystem::path(installer.release_directory("rel_1"));

	std::error_code ignored;
	std::filesystem::permissions(target, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec, ignored);

	tree.stage("rel_1", "app.exe", "second");
	const auto reinstalled = installer.install("rel_1", tree.cache_directory("rel_1"));

	for (const auto& entry : std::filesystem::directory_iterator(target.parent_path()))
	{
		if (Storage::is_internal_name(entry.path().filename().string()))
		{
			std::filesystem::permissions(entry.path(), std::filesystem::perms::owner_all, std::filesystem::perm_options::add, ignored);
		}
	}

	ASSERT_TRUE(reinstalled.has_value()) << (reinstalled.has_value() ? "" : reinstalled.error());
	EXPECT_EQ(read_file((target / "app.exe").string()), "second");

	auto releases = installer.installed();
	ASSERT_TRUE(releases.has_value());
	ASSERT_EQ(releases.value().size(), 1u);
	EXPECT_EQ(releases.value().at(0), "rel_1");
}

TEST(ReleaseInstallerTest, ReinstallKeepsTheInstalledReleaseWhenTheSwapCannotStart)
{
	if (!deletion_is_enforced())
	{
		GTEST_SKIP() << "this filesystem does not enforce directory write permission";
	}

	TemporaryTree tree;
	tree.stage("rel_1", "app.exe", "first");
	auto installer = make_installer(tree);

	ASSERT_TRUE(installer.install("rel_1", tree.cache_directory("rel_1")).has_value());

	tree.stage("rel_1", "app.exe", "second");
	ASSERT_TRUE(installer.stage("rel_1", tree.cache_directory("rel_1")).has_value());

	const auto releases = std::filesystem::path(installer.release_directory("rel_1")).parent_path();
	std::error_code ignored;
	std::filesystem::permissions(releases, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec, ignored);
	const auto published = Storage::publish_directory(releases, "rel_1");
	std::filesystem::permissions(releases, std::filesystem::perms::owner_all, std::filesystem::perm_options::add, ignored);

	ASSERT_FALSE(published.has_value());
	EXPECT_EQ(read_file((releases / "rel_1" / "app.exe").string()), "first");
	ASSERT_TRUE(installer.recover_interrupted().has_value());
	EXPECT_FALSE(std::filesystem::exists(releases / ".staging-rel_1"));
}

TEST(ReleaseInstallerTest, UndeletableLeftoversDoNotBlockRecoveryOrInstallation)
{
	if (!deletion_is_enforced())
	{
		GTEST_SKIP() << "this filesystem does not enforce directory write permission";
	}

	TemporaryTree tree;
	tree.stage("rel_1", "app.exe", "first");
	auto installer = make_installer(tree);
	ASSERT_TRUE(installer.install("rel_1", tree.cache_directory("rel_1")).has_value());
	const auto releases = std::filesystem::path(installer.release_directory("rel_1")).parent_path();
	const auto each_internal = [&](std::filesystem::perms permissions)
	{
		size_t count = 0;
		for (const auto& entry : std::filesystem::directory_iterator(releases))
		{
			if (Storage::is_internal_name(entry.path().filename().string()))
			{
				std::filesystem::permissions(entry.path(), permissions);
				++count;
			}
		}
		return count;
	};
	for (const auto* name : { ".retired-rel_1", ".staging-rel_1", ".staging-discard-1" })
	{
		tree.write(std::string("service/releases/") + name + "/leftover.txt", "leftover");
	}
	each_internal(std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);

	const auto recovered = installer.recover_interrupted();
	tree.stage("rel_1", "app.exe", "second");
	const auto reinstalled = installer.install("rel_1", tree.cache_directory("rel_1"));
	const auto retired = std::filesystem::exists(releases / ".retired-rel_1");
	const auto remaining = each_internal(std::filesystem::perms::owner_all);

	EXPECT_TRUE(recovered.has_value()) << (recovered.has_value() ? "" : recovered.error());
	EXPECT_TRUE(reinstalled.has_value()) << (reinstalled.has_value() ? "" : reinstalled.error());
	EXPECT_EQ(read_file((releases / "rel_1" / "app.exe").string()), "second");
	EXPECT_FALSE(std::filesystem::exists(releases / "rel_1" / "leftover.txt"));
	EXPECT_FALSE(retired) << "치우지 못한 이전 사본이 백업 이름으로 남았다";
	EXPECT_EQ(remaining, 3u);
	ASSERT_TRUE(installer.recover_interrupted().has_value());
	EXPECT_EQ(each_internal(std::filesystem::perms::owner_all), 0u);
}

TEST(ReleaseInstallerTest, InstallRecoversTheReleaseSlotLeftBehindByAnInterruptedSwap)
{
	TemporaryTree tree;
	tree.stage("rel_1", "app.exe", "first");
	auto installer = make_installer(tree);

	ASSERT_TRUE(installer.install("rel_1", tree.cache_directory("rel_1")).has_value());

	const auto target = std::filesystem::path(installer.release_directory("rel_1"));
	const auto retired = retired_directory(installer, "rel_1");

	std::error_code error;
	std::filesystem::rename(target, retired, error);
	ASSERT_FALSE(error) << error.message();
	ASSERT_FALSE(std::filesystem::exists(target));

	tree.stage("rel_1", "app.exe", "second");
	const auto reinstalled = installer.install("rel_1", tree.cache_directory("rel_1"));

	ASSERT_TRUE(reinstalled.has_value()) << (reinstalled.has_value() ? "" : reinstalled.error());
	EXPECT_EQ(read_file((target / "app.exe").string()), "second");
	EXPECT_FALSE(std::filesystem::exists(retired));
}

TEST(ReleaseInstallerTest, ReinstallLeavesNoRetiredDirectoryBehind)
{
	TemporaryTree tree;
	tree.stage("rel_1", "app.exe", "first");
	auto installer = make_installer(tree);

	ASSERT_TRUE(installer.install("rel_1", tree.cache_directory("rel_1")).has_value());

	tree.stage("rel_1", "app.exe", "second");
	ASSERT_TRUE(installer.install("rel_1", tree.cache_directory("rel_1")).has_value());

	EXPECT_FALSE(std::filesystem::exists(retired_directory(installer, "rel_1")));
}

TEST(ReleaseInstallerTest, InstallSweepsRetiredLeftoversFromEarlierSwaps)
{
	TemporaryTree tree;
	tree.stage("rel_1", "app.exe", "one");
	auto installer = make_installer(tree);

	auto leftover = retired_directory(installer, "rel_9");
	leftover += ".12345";
	std::filesystem::create_directories(leftover);
	std::ofstream(leftover / "app.exe") << "stale";

	ASSERT_TRUE(installer.install("rel_1", tree.cache_directory("rel_1")).has_value());

	EXPECT_FALSE(std::filesystem::exists(leftover));
}

TEST(ReleaseInstallerTest, InstalledAndPruneIgnoreRetiredDirectories)
{
	TemporaryTree tree;
	tree.stage("rel_1", "app.exe", "one");
	auto installer = make_installer(tree, 0);

	ASSERT_TRUE(installer.install("rel_1", tree.cache_directory("rel_1")).has_value());
	ASSERT_TRUE(installer.activate("rel_1").has_value());

	const auto retired = retired_directory(installer, "rel_9");
	std::filesystem::create_directories(retired);

	auto releases = installer.installed();
	ASSERT_TRUE(releases.has_value());
	ASSERT_EQ(releases.value().size(), 1u);
	EXPECT_EQ(releases.value().at(0), "rel_1");

	auto removed = installer.prune();
	ASSERT_TRUE(removed.has_value()) << (removed.has_value() ? "" : removed.error());
	EXPECT_EQ(removed.value(), 0u);
	EXPECT_TRUE(std::filesystem::exists(retired));
}

TEST(ReleaseInstallerTest, InstallRejectsInternalDirectoryNamesAsReleaseId)
{
	TemporaryTree tree;
	tree.stage("rel_1", "app.exe", "one");
	auto installer = make_installer(tree);

	for (const auto& release_id : { ".staging-rel_1", ".retired-rel_1" })
	{
		const auto installed = installer.install(release_id, tree.cache_directory("rel_1"));

		ASSERT_FALSE(installed.has_value()) << release_id;
		EXPECT_NE(installed.error().find("internal name"), std::string::npos) << installed.error();
	}
}

TEST(ReleaseInstallerTest, StartupRestoresTheOnlyActiveAndPreviousCopiesAndDropsIncompleteStaging)
{
	TemporaryTree tree;
	auto installer = make_installer(tree);
	for (const auto* id : { "v1", "v2" })
	{
		tree.stage(id, "app.exe", id);
		ASSERT_TRUE(installer.install(id, tree.cache_directory(id)).has_value());
		ASSERT_TRUE(installer.activate(id).has_value());
	}
	const auto link = tree.path("service/current");
	const auto links_supported = std::filesystem::is_symlink(link);
	if (links_supported)
	{
		ASSERT_TRUE(std::filesystem::remove(link));
		ASSERT_TRUE(TestSupport::create_test_link(installer.release_directory("v1"), link));
	}
	for (const auto* id : { "v1", "v2" })
	{
		std::filesystem::rename(installer.release_directory(id), retired_directory(installer, id));
	}
	const auto root = retired_directory(installer, "v2").parent_path();
	std::filesystem::create_directories(root / ".staging-other");
	std::filesystem::create_directories(root / ".retired-discard.123");
	ASSERT_TRUE(installer.recover_interrupted().has_value());
	ASSERT_TRUE(installer.recover_interrupted().has_value());
	EXPECT_FALSE(std::filesystem::exists(root / ".staging-other"));
	EXPECT_FALSE(std::filesystem::exists(root / ".retired-discard.123"));
	for (const auto* id : { "v1", "v2" })
	{
		EXPECT_EQ(read_file((root / id / "app.exe").string()), id);
	}
	if (links_supported)
	{
		EXPECT_TRUE(std::filesystem::equivalent(link, root / "v2"));
		tree.write("service/state.json", R"({"active":"","updated_at":"2026-12-25T00:00:00Z"})");
		ASSERT_TRUE(installer.recover_interrupted().has_value());
		EXPECT_FALSE(std::filesystem::is_symlink(link));
	}
}

TEST(ReleaseInstallerTest, RefusesSymbolicLinksInDownloadedFiles)
{
	TemporaryTree tree;
	auto installer = make_installer(tree);
	tree.stage("v1", "app.exe", "payload");
	const auto cache = std::filesystem::path(tree.cache_directory("v1"));
	if (!TestSupport::create_test_link(cache / "app.exe", cache / "alias"))
	{
		GTEST_SKIP() << "this filesystem or account cannot create symbolic links";
	}
	EXPECT_FALSE(installer.install("v1", cache.string()).has_value());
	EXPECT_FALSE(std::filesystem::exists(installer.release_directory("v1")));
}

TEST(ReleaseInstallerTest, VerifiesEveryStagedFileBeforeReplacingTheInstalledRelease)
{
	TemporaryTree tree;
	InstallOptions options;
	options.service_root = tree.service_root();
	options.require_verified_download = true;
	ReleaseInstaller installer(options);
	auto cache = tree.stage("v1", "bin/app", "abc");
	EXPECT_FALSE(installer.install("v1", cache).has_value());
	tree.write("cache/v1/.yirang-checksums.json", R"({"bin/app":"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"})");
	auto initial = installer.install("v1", cache);
	ASSERT_TRUE(initial.has_value()) << initial.error();
	EXPECT_TRUE(installer.matches_download("v1", cache).value_or(false));
	EXPECT_EQ(tree.read("service/releases/v1/.yirang-checksums.json"), tree.read("cache/v1/.yirang-checksums.json"));
	tree.stage("v1", "other", "unexpected");
	EXPECT_FALSE(installer.install("v1", cache).has_value());
	std::filesystem::remove(tree.path("cache/v1/other"));
	tree.stage("v1", "bin/app", "bad");
	EXPECT_FALSE(installer.install("v1", cache).has_value());
	std::filesystem::remove(tree.path("cache/v1/bin/app"));
	EXPECT_FALSE(installer.install("v1", cache).has_value());
	EXPECT_EQ(tree.read("service/releases/v1/bin/app"), "abc");
	tree.write("service/releases/v1/bin/app", "modified");
	EXPECT_FALSE(installer.matches_download("v1", cache).value_or(true));
}

TEST(ReleaseInstallerTest, SyncRequiresACompleteStagingTree)
{
	TemporaryTree tree;
	const auto staging = tree.root() / "cache";
	EXPECT_FALSE(Storage::sync_tree(staging));
	const auto path = tree.write("cache/bin/nested/app", "content");
	EXPECT_FALSE(Storage::sync_tree(path));
	ASSERT_TRUE(Storage::sync_tree(staging));
	EXPECT_EQ(read_file(path), "content");
}

TEST(ReleaseInstallerTest, SyncRefusesLinksAddedInsideStaging)
{
	TemporaryTree tree;
	const auto path = tree.write("cache/bin/nested/app", "content");
	if (!TestSupport::create_test_link(path, tree.root() / "cache" / "bin" / "alias"))
	{
		GTEST_SKIP() << "symbolic links are not available";
	}
	EXPECT_FALSE(Storage::sync_tree(tree.root() / "cache"));
	EXPECT_EQ(read_file(path), "content");
}
