/**
 * @file tests/unit/test_migration_install.cpp
 * @brief Regression tests for installing staged migration data into a fresh config directory.
 */

// test includes
#include "../tests_common.h"

#ifdef _WIN32
  // standard includes
  #include <algorithm>
  #include <array>
  #include <cstddef>
  #include <filesystem>
  #include <fstream>
  #include <iterator>
  #include <string>
  #include <string_view>

  // platform includes
  #include <windows.h>
  #include <winioctl.h>

  // local includes
  #include "src/app_catalog.h"
  #include "src/migration.h"

namespace {
  namespace fs = std::filesystem;
  using namespace std::literals;
  using namespace migration;

  constexpr auto valid_settings = "keyboard = false\n"sv;
  constexpr auto valid_apps = R"json({"env":{},"apps":[]})json"sv;

  std::string read_bytes(const fs::path &path) {
    std::ifstream input {path, std::ios::binary};
    return {std::istreambuf_iterator<char> {input}, std::istreambuf_iterator<char> {}};
  }

  void write_bytes(const fs::path &path, std::string_view bytes) {
    std::ofstream output {path, std::ios::binary};
    output << bytes;
    ASSERT_TRUE(output);
  }

  DWORD delete_access_error(const fs::path &path) {
    const auto handle = CreateFileW(path.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
      return GetLastError();
    }
    CloseHandle(handle);
    return ERROR_SUCCESS;
  }

  class scoped_subst_drive {
    std::wstring device;
    std::wstring target;

  public:
    explicit scoped_subst_drive(const fs::path &root):
        target {L"\\??\\" + root.native()} {
      std::ranges::replace(target, L'/', L'\\');
      const auto drives = GetLogicalDrives();
      if (!drives) {
        return;
      }
      for (wchar_t letter = L'Z'; letter >= L'D'; --letter) {
        if (drives & (1UL << (letter - L'A'))) {
          continue;
        }
        std::wstring candidate {letter, L':'};
        std::array<wchar_t, MAX_PATH> existing {};
        if (!QueryDosDeviceW(candidate.c_str(), existing.data(), existing.size()) && GetLastError() == ERROR_FILE_NOT_FOUND && DefineDosDeviceW(DDD_RAW_TARGET_PATH | DDD_NO_BROADCAST_SYSTEM, candidate.c_str(), target.c_str())) {
          device = std::move(candidate);
          return;
        }
      }
    }

    ~scoped_subst_drive() {
      if (!device.empty()) {
        EXPECT_TRUE(DefineDosDeviceW(DDD_RAW_TARGET_PATH | DDD_REMOVE_DEFINITION | DDD_EXACT_MATCH_ON_REMOVE | DDD_NO_BROADCAST_SYSTEM, device.c_str(), target.c_str()));
        std::array<wchar_t, MAX_PATH> existing {};
        const auto mapping = QueryDosDeviceW(device.c_str(), existing.data(), existing.size());
        const auto error = GetLastError();
        EXPECT_EQ(mapping, 0);
        EXPECT_EQ(error, ERROR_FILE_NOT_FOUND);
      }
    }

    scoped_subst_drive(const scoped_subst_drive &) = delete;
    scoped_subst_drive &operator=(const scoped_subst_drive &) = delete;

    fs::path root() const {
      return device.empty() ? fs::path {} : fs::path {device + L'\\'};
    }
  };

  bool create_test_junction(const fs::path &alias, const fs::path &target) {
    auto print_name = target.native();
    std::ranges::replace(print_name, L'/', L'\\');
    const auto substitute = L"\\??\\" + print_name;

    struct mount_point {
      ULONG tag;
      USHORT length;
      USHORT reserved;
      USHORT substitute_offset;
      USHORT substitute_length;
      USHORT print_offset;
      USHORT print_length;
      std::array<wchar_t, 2 * MAX_PATH> path;
    } buffer {};

    if (substitute.size() + print_name.size() + 2 > buffer.path.size() || !CreateDirectoryW(alias.c_str(), nullptr)) {
      return false;
    }
    buffer.tag = IO_REPARSE_TAG_MOUNT_POINT;
    buffer.substitute_length = static_cast<USHORT>(substitute.size() * sizeof(wchar_t));
    buffer.print_offset = buffer.substitute_length + sizeof(wchar_t);
    buffer.print_length = static_cast<USHORT>(print_name.size() * sizeof(wchar_t));
    constexpr auto common_header = offsetof(mount_point, substitute_offset);
    constexpr auto names_header = offsetof(mount_point, path) - common_header;
    buffer.length = static_cast<USHORT>(names_header + buffer.print_offset + buffer.print_length + sizeof(wchar_t));
    std::ranges::copy(substitute, buffer.path.begin());
    std::ranges::copy(print_name, buffer.path.begin() + substitute.size() + 1);
    const auto handle = CreateFileW(alias.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    DWORD returned = 0;
    const bool success = handle != INVALID_HANDLE_VALUE && DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, &buffer, common_header + buffer.length, nullptr, 0, &returned, nullptr);
    if (handle != INVALID_HANDLE_VALUE) {
      CloseHandle(handle);
    }
    if (!success) {
      RemoveDirectoryW(alias.c_str());
    }
    return success;
  }

  class MigrationInstall: public BaseTest {
  protected:
    fs::path root;
    fs::path destination;
    static inline thread_local HANDLE publication_reader = INVALID_HANDLE_VALUE;

    void SetUp() override {
      BaseTest::SetUp();
      const auto root_name = "migration-install-" + std::to_string(GetCurrentProcessId()) + '-' + std::to_string(GetTickCount64()) + '-' + std::to_string(sequence++);
      root = fs::path {SUNSHINE_TEST_BIN_DIR} / root_name;
      destination = root / "config";
      ASSERT_TRUE(fs::create_directory(root));
    }

    void TearDown() override {
      migration::test_support::set_apps_write_hook(nullptr);
      migration::test_support::set_import_publish_hook(nullptr);
      migration::test_support::set_import_published_hook(nullptr);
      migration::test_support::set_import_withdraw_hook(nullptr);
      close_publication_reader();
      std::error_code error;
      fs::remove_all(root, error);
      EXPECT_FALSE(error);
      BaseTest::TearDown();
    }

    void close_publication_reader() {
      if (publication_reader != INVALID_HANDLE_VALUE) {
        EXPECT_TRUE(CloseHandle(publication_reader));
        publication_reader = INVALID_HANDLE_VALUE;
      }
    }

    preview_result candidate() const {
      return preview(source_format::sunshine, valid_settings, valid_apps);
    }

    std::size_t count_import_directories() const {
      std::size_t count = 0;
      for (const auto &entry : fs::directory_iterator {root}) {
        if (entry.path().filename().native().starts_with(L".miranda-import-")) {
          ++count;
        }
      }
      return count;
    }

    fs::path staging_path() const {
      for (const auto &entry : fs::directory_iterator {root}) {
        if (entry.path().filename().native().starts_with(L".miranda-import-")) {
          return entry.path();
        }
      }
      return {};
    }

  private:
    static inline unsigned sequence = 0;
  };
}  // namespace

TEST_F(MigrationInstall, CommitsBothFilesAndPreservesSourceIdentitiesAndOrder) {
  const auto source_settings = root / "source.conf";
  const auto source_apps = root / "source.json";
  constexpr auto config = "keyboard = off\nfile_state = old-state.json\nfile_apps = custom-apps.json\n"sv;
  constexpr auto apps = R"json({"env":{"LIBRARY":"C:/Example"},"apps":[
    {"name":"First","uuid":"4B0095B4-8C70-401A-B14F-407FB9CCCDC8","id":"47","image-path":"../edits/custom.png","cmd":"example-command"},
    {"name":"Second","image-path":"./assets/steam.png"},
    {"name":"Third","uuid":"55140170-f36d-4c08-b31f-74bd554c786c","image-path":"desktop.png"}
  ]})json"sv;
  write_bytes(source_settings, config);
  write_bytes(source_apps, apps);
  const auto reviewed = read_preview(source_format::sunshine, source_settings, source_apps);
  ASSERT_TRUE(reviewed.ready);
  auto staged = stage_import(reviewed, destination);
  ASSERT_EQ(staged.status, import_status::staged);
  ASSERT_TRUE(staged.transaction);
  ASSERT_EQ(staged.issues.size(), reviewed.issues.size() + 1);
  EXPECT_TRUE(std::equal(reviewed.issues.begin(), reviewed.issues.end(), staged.issues.begin()));
  EXPECT_EQ(staged.issues.back(), (issue {document::applications, issue_code::asset_path_omitted, 1, "image-path"}));
  EXPECT_FALSE(fs::exists(destination));
  EXPECT_EQ(count_import_directories(), 1);

  EXPECT_EQ(staged.transaction->commit(), import_status::committed);
  EXPECT_EQ(staged.transaction->commit(), import_status::inactive);
  EXPECT_EQ(staged.transaction->rollback(), import_status::inactive);
  EXPECT_EQ(staged.transaction->abandon(), import_status::inactive);
  EXPECT_EQ(read_bytes(destination / "sunshine.conf"), "keyboard = false\n");
  EXPECT_EQ(read_bytes(source_settings), config);
  EXPECT_EQ(read_bytes(source_apps), apps);
  EXPECT_EQ(count_import_directories(), 0);
  EXPECT_EQ(std::distance(fs::directory_iterator {destination}, fs::directory_iterator {}), 2);

  auto catalog = proc::catalog::parse(read_bytes(destination / "apps.json"));
  const auto &entries = catalog.at("apps");
  ASSERT_EQ(entries.size(), 3);
  EXPECT_EQ(entries[0]["name"], "First");
  EXPECT_EQ(entries[0]["id"], "47");
  EXPECT_EQ(entries[0]["uuid"], "4b0095b4-8c70-401a-b14f-407fb9cccdc8");
  EXPECT_EQ(entries[0]["cmd"], "example-command");
  EXPECT_FALSE(entries[0].contains("image-path"));
  EXPECT_EQ(entries[1]["name"], "Second");
  EXPECT_EQ(entries[1]["image-path"], "steam.png");
  EXPECT_EQ(entries[2]["name"], "Third");
  EXPECT_EQ(entries[2]["uuid"], "55140170-f36d-4c08-b31f-74bd554c786c");
  EXPECT_EQ(entries[2]["image-path"], "desktop.png");
  for (const auto &entry : entries) {
    EXPECT_EQ(catalog.at("miranda-app-identity").at("allocated-ids").at(entry.at("id").get<std::string>()), entry.at("uuid"));
  }
  const auto before = catalog;
  EXPECT_NO_THROW(proc::catalog::normalize(catalog, {}));
  EXPECT_EQ(catalog, before);
}

TEST_F(MigrationInstall, InstallerRollsBackItsExactPublishedImport) {
  const auto source_settings = root / "source.conf";
  const auto source_apps = root / "source.json";
  write_bytes(source_settings, valid_settings);
  write_bytes(source_apps, valid_apps);
  const auto reviewed = read_preview(source_format::sunshine, source_settings, source_apps);
  auto staged = stage_import(reviewed, destination);
  ASSERT_EQ(staged.status, import_status::staged);
  EXPECT_EQ(staged.transaction->rollback(), import_status::inactive);
  ASSERT_EQ(staged.transaction->publish_for_installer(), import_status::committed);
  EXPECT_EQ(read_bytes(destination / "sunshine.conf"), valid_settings);
  EXPECT_TRUE(fs::exists(destination / "apps.json"));
  EXPECT_EQ(staged.transaction->abandon(), import_status::inactive);
  EXPECT_EQ(staged.transaction->commit(), import_status::inactive);

  EXPECT_EQ(staged.transaction->rollback(), import_status::rolled_back);
  EXPECT_EQ(staged.transaction->rollback(), import_status::inactive);
  EXPECT_FALSE(fs::exists(destination));
  EXPECT_EQ(count_import_directories(), 0);
  EXPECT_EQ(read_bytes(source_settings), valid_settings);
  EXPECT_EQ(read_bytes(source_apps), valid_apps);
}

TEST_F(MigrationInstall, ReleasingLiveAuthorityPreservesThePublishedImport) {
  auto staged = stage_import(candidate(), destination);
  ASSERT_EQ(staged.status, import_status::staged);
  ASSERT_EQ(staged.transaction->publish_for_installer(), import_status::committed);
  staged.transaction.reset();

  EXPECT_EQ(stage_import(candidate(), destination).status, import_status::destination_exists);
  EXPECT_EQ(read_bytes(destination / "sunshine.conf"), valid_settings);
  EXPECT_TRUE(fs::exists(destination / "apps.json"));
  EXPECT_EQ(count_import_directories(), 0);
}

TEST_F(MigrationInstall, PublishedImportWithAConflictingReaderRequiresReconciliation) {
  auto staged = stage_import(candidate(), destination);
  ASSERT_EQ(staged.status, import_status::staged);
  test_support::set_import_published_hook([](const fs::path &final) {
    const auto path = final / "apps.json";
    publication_reader = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    EXPECT_NE(publication_reader, INVALID_HANDLE_VALUE);
  });

  EXPECT_EQ(staged.transaction->publish_for_installer(), import_status::published_without_rollback);
  EXPECT_NE(publication_reader, INVALID_HANDLE_VALUE);
  close_publication_reader();
  EXPECT_EQ(staged.transaction->rollback(), import_status::inactive);
  EXPECT_EQ(staged.transaction->abandon(), import_status::inactive);
  EXPECT_EQ(staged.transaction->publish_for_installer(), import_status::inactive);
  EXPECT_EQ(read_bytes(destination / "sunshine.conf"), valid_settings);
  EXPECT_EQ(proc::catalog::parse(read_bytes(destination / "apps.json")).at("apps").size(), 0);
  EXPECT_EQ(count_import_directories(), 0);
}

TEST_F(MigrationInstall, AncestryGuardsRefuseConcurrentDeleteAccessDuringStagingAndLivePublication) {
  const auto parent = root / "parent";
  ASSERT_TRUE(fs::create_directory(parent));
  const auto final = parent / "config";
  for (const auto &ancestor : {root, parent}) {
    ASSERT_EQ(delete_access_error(ancestor), ERROR_SUCCESS);
  }
  auto staged = stage_import(candidate(), final);
  ASSERT_EQ(staged.status, import_status::staged);
  for (const auto &ancestor : {root, parent}) {
    EXPECT_EQ(delete_access_error(ancestor), ERROR_SHARING_VIOLATION);
  }
  ASSERT_EQ(staged.transaction->publish_for_installer(), import_status::committed);
  for (const auto &ancestor : {root, parent, final}) {
    EXPECT_EQ(delete_access_error(ancestor), ERROR_SHARING_VIOLATION);
  }
  EXPECT_EQ(staged.transaction->rollback(), import_status::rolled_back);
  for (const auto &ancestor : {root, parent}) {
    EXPECT_EQ(delete_access_error(ancestor), ERROR_SUCCESS);
  }
}

TEST_F(MigrationInstall, WithdrawalRefusesAnOccupiedStagingNameAndPreservesBothDirectories) {
  auto staged = stage_import(candidate(), destination);
  ASSERT_EQ(staged.status, import_status::staged);
  const auto sibling = staging_path();
  ASSERT_FALSE(sibling.empty());
  ASSERT_EQ(staged.transaction->publish_for_installer(), import_status::committed);
  ASSERT_TRUE(fs::create_directory(sibling));
  write_bytes(sibling / "foreign.txt", "foreign sibling");

  EXPECT_EQ(staged.transaction->rollback(), import_status::withdrawal_failed);
  EXPECT_EQ(staged.transaction->rollback(), import_status::inactive);
  EXPECT_EQ(read_bytes(destination / "sunshine.conf"), valid_settings);
  EXPECT_TRUE(fs::exists(destination / "apps.json"));
  EXPECT_EQ(read_bytes(sibling / "foreign.txt"), "foreign sibling");
}

TEST_F(MigrationInstall, RollbackPreservesEditedImportsAndConsumesAuthority) {
  auto staged = stage_import(candidate(), destination);
  ASSERT_EQ(staged.status, import_status::staged);
  ASSERT_EQ(staged.transaction->publish_for_installer(), import_status::committed);
  write_bytes(destination / "sunshine.conf", "user settings");

  EXPECT_EQ(staged.transaction->rollback(), import_status::rollback_changed);
  EXPECT_EQ(read_bytes(destination / "sunshine.conf"), "user settings");
  EXPECT_TRUE(fs::exists(destination / "apps.json"));
  write_bytes(destination / "sunshine.conf", valid_settings);
  EXPECT_EQ(staged.transaction->rollback(), import_status::inactive);
  EXPECT_EQ(count_import_directories(), 0);
}

TEST_F(MigrationInstall, RollbackPreservesAReplacementWithTheSameBytes) {
  auto staged = stage_import(candidate(), destination);
  ASSERT_EQ(staged.status, import_status::staged);
  ASSERT_EQ(staged.transaction->publish_for_installer(), import_status::committed);
  const auto settings = destination / "sunshine.conf";
  fs::rename(settings, root / "original.conf");
  write_bytes(settings, valid_settings);

  EXPECT_EQ(staged.transaction->rollback(), import_status::rollback_changed);
  EXPECT_EQ(read_bytes(settings), valid_settings);
  EXPECT_EQ(read_bytes(root / "original.conf"), valid_settings);
  EXPECT_TRUE(fs::exists(destination / "apps.json"));
}

TEST_F(MigrationInstall, RollbackPreservesUnexpectedEntriesAndAlternateDataStreams) {
  auto staged = stage_import(candidate(), destination);
  ASSERT_EQ(staged.status, import_status::staged);
  ASSERT_EQ(staged.transaction->publish_for_installer(), import_status::committed);
  write_bytes(destination / "extra.txt", "extra");
  EXPECT_EQ(staged.transaction->rollback(), import_status::rollback_changed);
  EXPECT_EQ(read_bytes(destination / "extra.txt"), "extra");
  EXPECT_EQ(read_bytes(destination / "sunshine.conf"), valid_settings);

  const auto other = root / "other-config";
  auto second = stage_import(candidate(), other);
  ASSERT_EQ(second.status, import_status::staged);
  ASSERT_EQ(second.transaction->publish_for_installer(), import_status::committed);
  const auto stream = other / "apps.json:extra";
  write_bytes(stream, "alternate data");
  EXPECT_EQ(second.transaction->rollback(), import_status::rollback_changed);
  EXPECT_EQ(read_bytes(stream), "alternate data");
  EXPECT_EQ(read_bytes(other / "sunshine.conf"), valid_settings);
}

TEST_F(MigrationInstall, DivergenceAfterWithdrawalRestoresTheWholeImportWithoutCleanup) {
  auto staged = stage_import(candidate(), destination);
  ASSERT_EQ(staged.status, import_status::staged);
  ASSERT_EQ(staged.transaction->publish_for_installer(), import_status::committed);
  test_support::set_import_withdraw_hook([](const fs::path &final, const fs::path &withdrawn) {
    EXPECT_FALSE(fs::exists(final));
    write_bytes(withdrawn / "sunshine.conf", "changed during withdrawal");
    write_bytes(withdrawn / "extra.txt", "extra");
  });

  EXPECT_EQ(staged.transaction->rollback(), import_status::rollback_changed);
  EXPECT_EQ(read_bytes(destination / "sunshine.conf"), "changed during withdrawal");
  EXPECT_EQ(read_bytes(destination / "extra.txt"), "extra");
  EXPECT_TRUE(fs::exists(destination / "apps.json"));
  EXPECT_EQ(count_import_directories(), 0);
}

TEST_F(MigrationInstall, DivergentWithdrawalWithAReplacementDestinationRequiresReconciliation) {
  auto staged = stage_import(candidate(), destination);
  ASSERT_EQ(staged.status, import_status::staged);
  const auto sibling = staging_path();
  ASSERT_FALSE(sibling.empty());
  ASSERT_EQ(staged.transaction->publish_for_installer(), import_status::committed);
  test_support::set_import_withdraw_hook([](const fs::path &final, const fs::path &withdrawn) {
    write_bytes(withdrawn / "extra.txt", "preserve");
    write_bytes(final, "replacement");
  });

  EXPECT_EQ(staged.transaction->rollback(), import_status::reconciliation_required);
  EXPECT_EQ(read_bytes(destination), "replacement");
  EXPECT_EQ(read_bytes(sibling / "sunshine.conf"), valid_settings);
  EXPECT_TRUE(fs::exists(sibling / "apps.json"));
  EXPECT_EQ(read_bytes(sibling / "extra.txt"), "preserve");
}

TEST_F(MigrationInstall, CommitsACanonicalCatalogLargerThanTheSourceIngressLimit) {
  constexpr auto source_limit = 4 * 1024 * 1024;
  constexpr auto suffix = R"json("}]})json"sv;
  std::string apps = R"json({"env":{},"apps":[{"name":"Example","cmd":")json";
  const auto command_size = source_limit - 1 - apps.size() - suffix.size();
  apps.append(command_size, 'a');
  apps += suffix;
  const auto source_settings = root / "source.conf";
  const auto source_apps = root / "source.json";
  write_bytes(source_settings, valid_settings);
  write_bytes(source_apps, apps);

  const auto reviewed = read_preview(source_format::sunshine, source_settings, source_apps);
  ASSERT_TRUE(reviewed.ready);
  ASSERT_TRUE(reviewed.applications);
  ASSERT_GT(reviewed.applications->size(), source_limit);
  EXPECT_FALSE(preview(source_format::sunshine, valid_settings, *reviewed.applications).ready);
  auto staged = stage_import(reviewed, destination);
  ASSERT_EQ(staged.status, import_status::staged);
  EXPECT_EQ(staged.transaction->commit(), import_status::committed);
  const auto catalog = proc::catalog::parse(read_bytes(destination / "apps.json"));
  EXPECT_EQ(catalog.at("apps").at(0).at("cmd").get_ref<const std::string &>().size(), command_size);
  EXPECT_EQ(read_bytes(source_apps), apps);
}

TEST_F(MigrationInstall, RejectsExistingAndRacingDestinationsWithoutOverwriting) {
  write_bytes(destination, "existing file");
  EXPECT_EQ(stage_import(candidate(), destination).status, import_status::destination_exists);
  EXPECT_EQ(read_bytes(destination), "existing file");
  ASSERT_TRUE(fs::remove(destination));
  ASSERT_TRUE(fs::create_directory(destination));
  EXPECT_EQ(stage_import(candidate(), destination).status, import_status::destination_exists);
  EXPECT_TRUE(fs::is_empty(destination));
  ASSERT_TRUE(fs::remove(destination));

  auto staged = stage_import(candidate(), destination);
  ASSERT_EQ(staged.status, import_status::staged);
  ASSERT_TRUE(fs::create_directory(destination));
  write_bytes(destination / "sunshine.conf", "racing settings");
  EXPECT_EQ(staged.transaction->commit(), import_status::destination_exists);
  EXPECT_EQ(staged.transaction->abandon(), import_status::abandoned);
  EXPECT_EQ(read_bytes(destination / "sunshine.conf"), "racing settings");
  EXPECT_FALSE(fs::exists(destination / "apps.json"));
  EXPECT_EQ(count_import_directories(), 0);
}

TEST_F(MigrationInstall, OnlyOneOfTwoStagedTransactionsCanPublish) {
  auto first = stage_import(candidate(), destination);
  auto second = stage_import(candidate(), destination);
  ASSERT_EQ(first.status, import_status::staged);
  ASSERT_EQ(second.status, import_status::staged);
  EXPECT_EQ(count_import_directories(), 2);
  EXPECT_EQ(second.transaction->commit(), import_status::committed);
  EXPECT_EQ(first.transaction->commit(), import_status::destination_exists);
  EXPECT_EQ(first.transaction->abandon(), import_status::abandoned);
  EXPECT_EQ(count_import_directories(), 0);
  EXPECT_EQ(read_bytes(destination / "sunshine.conf"), valid_settings);
  EXPECT_TRUE(fs::exists(destination / "apps.json"));
}

TEST_F(MigrationInstall, NativeRenameRefusesALastMomentDestinationAndDetectsStagedChangesOnRetry) {
  auto staged = stage_import(candidate(), destination);
  ASSERT_EQ(staged.status, import_status::staged);
  const auto stage = staging_path();
  ASSERT_FALSE(stage.empty());
  test_support::set_import_publish_hook([](const fs::path &final) {
    ASSERT_TRUE(fs::create_directory(final));
    write_bytes(final / "apps.json", "racing catalog");
  });
  EXPECT_EQ(staged.transaction->commit(), import_status::destination_exists);
  test_support::set_import_publish_hook(nullptr);
  EXPECT_EQ(read_bytes(destination / "apps.json"), "racing catalog");
  EXPECT_FALSE(fs::exists(destination / "sunshine.conf"));
  ASSERT_TRUE(fs::remove(destination / "apps.json"));
  ASSERT_TRUE(fs::remove(destination));

  write_bytes(stage / "apps.json", "changed after the failed publication");
  EXPECT_EQ(staged.transaction->commit(), import_status::stage_changed);
  EXPECT_FALSE(fs::exists(destination));
  EXPECT_EQ(staged.transaction->abandon(), import_status::abandoned);
  EXPECT_EQ(count_import_directories(), 0);
}

TEST_F(MigrationInstall, SecondFileFailureRollsBackWithoutPublishing) {
  test_support::set_apps_write_hook([](const fs::path &) {
    return false;
  });
  const auto failed = stage_import(candidate(), destination);
  EXPECT_EQ(failed.status, import_status::prepare_failed);
  EXPECT_FALSE(failed.transaction);
  EXPECT_FALSE(fs::exists(destination));
  EXPECT_EQ(count_import_directories(), 0);

  test_support::set_apps_write_hook(nullptr);
  auto retry = stage_import(candidate(), destination);
  ASSERT_EQ(retry.status, import_status::staged);
  retry.transaction.reset();
  EXPECT_FALSE(fs::exists(destination));
  EXPECT_EQ(count_import_directories(), 0);
}

TEST_F(MigrationInstall, UnexpectedStagingEntriesBlockCommitAndSurviveAbandonment) {
  auto staged = stage_import(candidate(), destination);
  ASSERT_EQ(staged.status, import_status::staged);
  const auto stage = staging_path();
  ASSERT_FALSE(stage.empty());
  write_bytes(stage / "unexpected.txt", "untouched");
  EXPECT_EQ(staged.transaction->commit(), import_status::stage_changed);
  EXPECT_EQ(staged.transaction->abandon(), import_status::cleanup_failed);
  EXPECT_FALSE(fs::exists(destination));
  EXPECT_EQ(read_bytes(stage / "unexpected.txt"), "untouched");
  EXPECT_FALSE(fs::exists(stage / "apps.json"));
  EXPECT_FALSE(fs::exists(stage / "sunshine.conf"));
  EXPECT_TRUE(fs::remove(stage / "unexpected.txt"));
  EXPECT_EQ(staged.transaction->abandon(), import_status::abandoned);
  EXPECT_EQ(count_import_directories(), 0);
}

TEST_F(MigrationInstall, RejectsCorruptMissingAndModifiedReviewDataBeforeWriting) {
  const auto broken = preview(source_format::sunshine, valid_settings, R"json({"apps":[],"apps":[]})json"sv);
  EXPECT_EQ(stage_import(broken, destination).status, import_status::invalid_preview);
  const auto incomplete = preview(source_format::sunshine, valid_settings, std::nullopt);
  EXPECT_EQ(stage_import(incomplete, destination).status, import_status::invalid_preview);

  auto modified = candidate();
  modified.settings->append("file_state = ../pairing-secret.json\n");
  EXPECT_EQ(stage_import(modified, destination).status, import_status::invalid_preview);
  modified = candidate();
  modified.applications = R"json({"env":{},"apps":[],"miranda-app-identity":{"version":1,"allocated-ids":{}}})json";
  EXPECT_EQ(stage_import(modified, destination).status, import_status::invalid_preview);
  modified = candidate();
  modified.applications->resize(16 * 1024 * 1024 + 1, ' ');
  const auto too_large = stage_import(modified, destination);
  EXPECT_EQ(too_large.status, import_status::invalid_preview);
  ASSERT_EQ(too_large.issues.size(), 1);
  EXPECT_EQ(too_large.issues.front(), (issue {document::applications, issue_code::candidate_size_limit, std::nullopt, ""}));
  EXPECT_EQ(stage_import(candidate(), root / ".." / "config").status, import_status::unsupported_storage);
  EXPECT_FALSE(fs::exists(destination));
  EXPECT_EQ(count_import_directories(), 0);
}

TEST_F(MigrationInstall, RefusesReparseAncestorsAndExistingReparseDestinations) {
  const auto ordinary = root / "ordinary";
  ASSERT_TRUE(fs::create_directory(ordinary));
  const auto alias = root / "alias";
  if (!create_test_junction(alias, ordinary)) {
    GTEST_SKIP() << "The fixture filesystem did not permit a directory junction";
  }
  EXPECT_EQ(stage_import(candidate(), alias / "config").status, import_status::unsupported_storage);
  EXPECT_EQ(stage_import(candidate(), alias).status, import_status::destination_exists);
  EXPECT_TRUE(fs::is_empty(ordinary));
  EXPECT_TRUE(RemoveDirectoryW(alias.c_str()));
  EXPECT_EQ(count_import_directories(), 0);
}

TEST_F(MigrationInstall, RejectsADriveAliasThatWouldSkipVolumeAncestry) {
  const scoped_subst_drive alias {root};
  const auto drive_root = alias.root();
  if (drive_root.empty()) {
    GTEST_SKIP() << "The fixture could not create an unused DOS drive alias";
  }
  ASSERT_EQ(GetDriveTypeW(drive_root.c_str()), DRIVE_FIXED);
  const auto directory_info = [](const fs::path &directory) {
    BY_HANDLE_FILE_INFORMATION info {};
    constexpr auto access = FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES;
    constexpr auto flags = FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT;
    const auto handle = CreateFileW(directory.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, flags, nullptr);
    EXPECT_NE(handle, INVALID_HANDLE_VALUE);
    if (handle != INVALID_HANDLE_VALUE) {
      EXPECT_TRUE(GetFileInformationByHandle(handle, &info));
      EXPECT_TRUE(CloseHandle(handle));
    }
    return info;
  };
  const auto aliased = directory_info(L"\\\\?\\" + drive_root.native());
  const auto actual = directory_info(root);
  EXPECT_EQ(aliased.dwVolumeSerialNumber, actual.dwVolumeSerialNumber);
  EXPECT_EQ(aliased.nFileIndexHigh, actual.nFileIndexHigh);
  EXPECT_EQ(aliased.nFileIndexLow, actual.nFileIndexLow);

  EXPECT_EQ(stage_import(candidate(), drive_root / "config").status, import_status::unsupported_storage);
  EXPECT_TRUE(fs::is_empty(root));
  auto direct = stage_import(candidate(), destination);
  ASSERT_EQ(direct.status, import_status::staged);
  EXPECT_EQ(direct.transaction->abandon(), import_status::abandoned);
}
#endif
