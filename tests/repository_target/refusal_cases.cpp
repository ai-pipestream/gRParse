// A target or a setting refused before anything is sent.

#include "cases.h"
#include "common.h"

#include <stdexcept>
#include <string>

#include <grpcpp/grpcpp.h>

#include "google/rpc/status.pb.h"
#include "../../src/storage/connectors.h"
#include "../../src/targets/repository_target.h"
#include "../../src/targets/target_step.h"
#include "support/check.h"

namespace repository_target_test {

namespace storage = grparse::storage;

namespace {

parsev1::OptionRejection rejection_of(const grpc::Status& status) {
  google::rpc::Status rich;
  require(rich.ParseFromString(status.error_details()), "the refusal carries status details");
  require_equal(rich.details_size(), 1, "the refusal carries one typed detail");
  parsev1::OptionRejection rejection;
  require(rich.details(0).UnpackTo(&rejection), "the detail is an OptionRejection");
  return rejection;
}

}  // namespace

void verify_a_server_with_no_repository_refuses_the_target_by_name() {
  ScopedEnv address("GRPARSE_REPOSITORY_TARGET", nullptr);
  parsev1::Target target;
  *target.mutable_repository() = sample_target();
  require(targets::needs_delivery(target), "a repository target asks for the target step");
  require_equal(storage::target_kind(target), "repository", "the target's kind name");

  const grpc::Status status = storage::check_target_allowed(target);
  require_equal(static_cast<int>(status.error_code()),
                static_cast<int>(grpc::StatusCode::INVALID_ARGUMENT),
                "an unconfigured repository refuses the request before the conversion");
  const parsev1::OptionRejection rejection = rejection_of(status);
  require_equal(rejection.option_path(), "target.repository", "the rejected option");
  require_equal(static_cast<int>(rejection.reason()),
                static_cast<int>(parsev1::OPTION_REJECTION_REASON_NOT_ALLOWED),
                "the refusal is policy, not a malformed request");
  require(status.error_message().find("GRPARSE_REPOSITORY_TARGET") != std::string::npos,
          "the refusal names the setting that turns the target on");

  // The step itself refuses the same way: nothing falls back to another
  // target, and nothing is reported as delivered.
  parsev1::TargetResult result;
  const grpc::Status delivered = targets::deliver(target, sample_conversion(), &result);
  require_equal(static_cast<int>(delivered.error_code()),
                static_cast<int>(grpc::StatusCode::INVALID_ARGUMENT),
                "the target step refuses an unconfigured repository too");
  require(!result.has_repository() && !result.has_archive() && result.objects_size() == 0,
          "a refused repository target delivers nothing anywhere");
}

void verify_a_listed_target_policy_must_name_the_repository() {
  RepositoryFixture fixture;
  const std::string address = fixture.address();
  ScopedEnv configured("GRPARSE_REPOSITORY_TARGET", address.c_str());
  parsev1::Target target;
  *target.mutable_repository() = sample_target();
  {
    ScopedEnv listed("GRPARSE_ALLOWED_TARGET_TYPES", "zip,s3");
    const grpc::Status status = storage::check_target_allowed(target);
    require(!status.ok(), "a target list that omits the repository refuses it");
    require_equal(static_cast<int>(rejection_of(status).reason()),
                  static_cast<int>(parsev1::OPTION_REJECTION_REASON_NOT_ALLOWED),
                  "the omission is a policy refusal");
  }
  {
    ScopedEnv listed("GRPARSE_ALLOWED_TARGET_TYPES", "zip, repository");
    require(storage::check_target_allowed(target).ok(),
            "a target list that names the repository allows it");
  }
  {
    ScopedEnv listed("GRPARSE_ALLOWED_TARGET_TYPES", nullptr);
    require(storage::check_target_allowed(target).ok(),
            "with no list, configuring a repository is what allows the target");
  }
  require_equal(fixture.repository.uploads() + fixture.repository.reads(), 0,
                "checking a target dials nothing");
}

void verify_an_incomplete_target_is_refused_field_by_field() {
  RepositoryFixture fixture;
  const std::string address = fixture.address();
  ScopedEnv configured("GRPARSE_REPOSITORY_TARGET", address.c_str());
  const struct {
    void (*edit)(parsev1::RepositoryTarget*);
    std::string path;
  } cases[] = {
      {[](parsev1::RepositoryTarget* t) { t->set_account_id("  "); },
       "target.repository.account_id"},
      {[](parsev1::RepositoryTarget* t) { t->clear_datasource_id(); },
       "target.repository.datasource_id"},
      {[](parsev1::RepositoryTarget* t) { t->set_doc_id(""); }, "target.repository.doc_id"},
      {[](parsev1::RepositoryTarget* t) { t->set_doc_id(std::string(201, 'd')); },
       "target.repository.doc_id"},
      {[](parsev1::RepositoryTarget* t) { t->set_connector_id(" "); },
       "target.repository.connector_id"},
      {[](parsev1::RepositoryTarget* t) { t->set_drive(""); }, "target.repository.drive"},
      {[](parsev1::RepositoryTarget* t) { t->set_operation_id(std::string(181, 'o')); },
       "target.repository.operation_id"},
      {[](parsev1::RepositoryTarget* t) { t->clear_expected(); }, "target.repository.expected"},
      {[](parsev1::RepositoryTarget* t) { t->set_create(false); }, "target.repository.create"},
      {[](parsev1::RepositoryTarget* t) { t->set_revision(0); }, "target.repository.revision"},
  };
  for (const auto& one : cases) {
    parsev1::Target target;
    *target.mutable_repository() = sample_target();
    one.edit(target.mutable_repository());
    const grpc::Status status = storage::check_target_allowed(target);
    require_equal(static_cast<int>(status.error_code()),
                  static_cast<int>(grpc::StatusCode::INVALID_ARGUMENT),
                  one.path + " is refused as the caller's to fix");
    const parsev1::OptionRejection rejection = rejection_of(status);
    require_equal(rejection.option_path(), one.path, "the refusal names the field");
    require_equal(static_cast<int>(rejection.reason()),
                  static_cast<int>(parsev1::OPTION_REJECTION_REASON_INVALID),
                  one.path + " is an invalid value");
  }
  require_equal(fixture.repository.uploads() + fixture.repository.reads(), 0,
                "a refused target dials nothing");
}

void verify_the_settings_are_read_strictly_and_never_print_the_credential() {
  {
    ScopedEnv address("GRPARSE_REPOSITORY_TARGET", "  ");
    require(!targets::repository_config_from_environment().has_value(),
            "a blank address is no repository");
    require_equal(targets::describe_repository_setting(),
                  "gRParse repository target: not configured",
                  "the startup line of a server with no repository");
  }
  ScopedEnv address("GRPARSE_REPOSITORY_TARGET", "repo.internal:9090");
  ScopedEnv token("GRPARSE_REPOSITORY_API_TOKEN", "s3cr3t-token\n");
  {
    ScopedEnv tls("GRPARSE_REPOSITORY_TLS", "true");
    ScopedEnv timeout("GRPARSE_REPOSITORY_TIMEOUT_SECONDS", "45");
    const auto config = targets::repository_config_from_environment();
    require(config.has_value(), "an address configures the repository");
    require_equal(config->address, "repo.internal:9090", "the address");
    require_equal(config->api_token, "s3cr3t-token", "the credential, without its newline");
    require(config->tls, "TLS is on when asked for");
    require_equal(config->deadline.count(), 45, "the per-call deadline");
    const std::string line = targets::describe_repository_setting();
    require(line.find("repo.internal:9090") != std::string::npos, "the line names the address");
    require(line.find("api token set") != std::string::npos, "the line says a token is set");
    require(line.find("s3cr3t") == std::string::npos, "the line never holds the credential");
  }
  const auto refuses = [](const char* variable, const char* value) {
    ScopedEnv bad(variable, value);
    try {
      targets::repository_config_from_environment();
    } catch (const std::invalid_argument& error) {
      require(std::string(error.what()).find(variable) != std::string::npos,
              "the failure names the variable");
      return;
    }
    throw std::runtime_error(std::string(variable) + "=" + value + " was accepted");
  };
  refuses("GRPARSE_REPOSITORY_TLS", "yes");
  refuses("GRPARSE_REPOSITORY_TIMEOUT_SECONDS", "0");
  refuses("GRPARSE_REPOSITORY_TIMEOUT_SECONDS", "30s");
  refuses("GRPARSE_REPOSITORY_API_TOKEN", "tok\x01" "en");
}

}  // namespace repository_target_test

