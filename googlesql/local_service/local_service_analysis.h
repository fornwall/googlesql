//
// Copyright 2019 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//

#ifndef GOOGLESQL_LOCAL_SERVICE_LOCAL_SERVICE_ANALYSIS_H_
#define GOOGLESQL_LOCAL_SERVICE_LOCAL_SERVICE_ANALYSIS_H_

#include <stddef.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "google/protobuf/descriptor.pb.h"
#include "google/protobuf/descriptor.h"
#include "googlesql/common/errors.h"
#include "googlesql/local_service/local_service.pb.h"
#include "googlesql/local_service/state.h"
#include "googlesql/proto/options.pb.h"
#include "googlesql/public/analyzer.h"
#include "googlesql/public/constant_evaluator.h"
#include "googlesql/public/parse_resume_location.h"
#include "googlesql/public/parse_resume_location.pb.h"
#include "googlesql/public/simple_catalog.h"
#include "googlesql/public/simple_table.pb.h"
#include "googlesql/public/type.h"
#include "absl/container/flat_hash_set.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "googlesql/base/status.h"
#include "googlesql/base/status_macros.h"

namespace googlesql {
namespace local_service {

// Populate the existing pools into the map with existing indices, to make sure
// the serialized type will use the same indices.
//
// Shared between the analysis-only local service implementation below and the
// evaluator-backed GoogleSqlLocalServiceImpl.
void PopulateExistingPoolsToFileDescriptorSetMap(
    const std::vector<const google::protobuf::DescriptorPool*>& pools,
    FileDescriptorSetMap* file_descriptor_set_map);

class RegisteredDescriptorPoolState : public GenericState {
 public:
  RegisteredDescriptorPoolState() = delete;
  RegisteredDescriptorPoolState(const RegisteredDescriptorPoolState&) = delete;

  RegisteredDescriptorPoolState& operator=(
      const RegisteredDescriptorPoolState&) = delete;

  static absl::StatusOr<std::unique_ptr<RegisteredDescriptorPoolState>> Create(
      const google::protobuf::FileDescriptorSet& fdset);

  const google::protobuf::DescriptorPool* pool();

 private:
  friend class RegisteredDescriptorPoolPool;
  class builtin_descriptor_pool_t {};
  explicit RegisteredDescriptorPoolState(builtin_descriptor_pool_t)
      : is_builtin_(true) {}
  explicit RegisteredDescriptorPoolState(
      std::unique_ptr<const google::protobuf::DescriptorPool> pool)
      : pool_(std::move(pool)), is_builtin_(false) {}
  const std::unique_ptr<const google::protobuf::DescriptorPool> pool_ = nullptr;
  const bool is_builtin_ = false;
};

class RegisteredDescriptorPoolPool
    : public SharedStatePool<RegisteredDescriptorPoolState> {
 public:
  RegisteredDescriptorPoolPool();

  std::shared_ptr<RegisteredDescriptorPoolState>
  GetBuiltinDescriptorPoolState() {
    return builtin_pool_;
  }

 private:
  std::shared_ptr<RegisteredDescriptorPoolState> builtin_pool_;
};

class RegisteredCatalogState : public GenericState {
 public:
  RegisteredCatalogState() = delete;
  RegisteredCatalogState(const RegisteredCatalogState&) = delete;
  RegisteredCatalogState& operator=(const RegisteredCatalogState&) = delete;

  static absl::StatusOr<std::unique_ptr<RegisteredCatalogState>> Create(
      const SimpleCatalogProto& proto,
      const google::protobuf::Map<std::string, TableContent>& tables_contents,
      const std::vector<const google::protobuf::DescriptorPool*>& pools,
      absl::flat_hash_set<int64_t> owned_descriptor_pool_ids = {});

  // Ideally, this would be const, however, the googlesql analyzer API
  // requires this be mutable (even though it does ever mutate anything).
  SimpleCatalog* GetCatalog() { return catalog_.get(); }

  const absl::flat_hash_set<int64_t>& owned_descriptor_pool_ids() const {
    return owned_descriptor_pool_ids_;
  }

 private:
  RegisteredCatalogState(std::unique_ptr<SimpleCatalog> catalog,
                         absl::flat_hash_set<int64_t> owned_descriptor_pool_ids)
      : catalog_(std::move(catalog)),
        owned_descriptor_pool_ids_(std::move(owned_descriptor_pool_ids)) {}

  static absl::StatusOr<std::unique_ptr<SimpleTable>> DeserializeTable(
      absl::string_view name, const SimpleTableProto& proto,
      const google::protobuf::Map<std::string, TableContent>& tables_contents,
      const TypeDeserializer& type_deserializer);

  const std::unique_ptr<SimpleCatalog> catalog_;
  const absl::flat_hash_set<int64_t> owned_descriptor_pool_ids_;
};

class RegisteredCatalogPool : public SharedStatePool<RegisteredCatalogState> {};

// Implementation of the analysis-side RPCs of the GoogleSqlLocalService RPC
// service: everything except the Prepare/Evaluate/Unprepare RPC families,
// which are implemented by the GoogleSqlLocalServiceImpl subclass.
//
// This class has no dependency on the evaluator or the reference
// implementation, so consumers that only parse and analyze SQL can depend on
// //googlesql/local_service:local_service_analysis and avoid compiling the
// evaluator.
class GoogleSqlLocalServiceAnalysisImpl {
 public:
  GoogleSqlLocalServiceAnalysisImpl();
  GoogleSqlLocalServiceAnalysisImpl(const GoogleSqlLocalServiceAnalysisImpl&) =
      delete;
  GoogleSqlLocalServiceAnalysisImpl& operator=(
      const GoogleSqlLocalServiceAnalysisImpl&) = delete;
  virtual ~GoogleSqlLocalServiceAnalysisImpl();

  absl::Status GetTableFromProto(const TableFromProtoRequest& request,
                                 SimpleTableProto* response);

  absl::Status GetBuiltinFunctions(
      const GoogleSQLBuiltinFunctionOptionsProto& proto,
      GetBuiltinFunctionsResponse* resp);

  absl::Status Analyze(const AnalyzeRequest& request,
                       AnalyzeResponse* response);

  absl::Status AnalyzeImpl(
      const AnalyzeRequest& request,
      const std::vector<const google::protobuf::DescriptorPool*>& pools,
      // Analyzer requires a non-const catalog, however
      // is not mutated in practice.
      Catalog* catalog, AnalyzeResponse* response);

  absl::Status AnalyzeExpressionImpl(
      const AnalyzeRequest& request,
      const std::vector<const google::protobuf::DescriptorPool*>& pools,
      // Analyzer requires a non-const catalog, however
      // is not mutated in practice.
      Catalog* catalog, AnalyzeResponse* response);

  absl::Status BuildSql(const BuildSqlRequest& request,
                        BuildSqlResponse* response);

  // Note, this also can handle scripts.
  absl::Status ExtractTableNamesFromStatement(
      const ExtractTableNamesFromStatementRequest& request,
      ExtractTableNamesFromStatementResponse* response);

  // Note, this does not handle scripts.
  absl::Status ExtractTableNamesFromNextStatement(
      const ExtractTableNamesFromNextStatementRequest& request,
      ExtractTableNamesFromNextStatementResponse* response);

  absl::Status SerializeResolvedOutput(
      const AnalyzerOutput* output,
      const std::vector<const google::protobuf::DescriptorPool*>& pools,
      absl::string_view statement, AnalyzeResponse* response);

  absl::Status FormatSql(const FormatSqlRequest& request,
                         FormatSqlResponse* response);

  absl::Status LenientFormatSql(const FormatSqlRequest& request,
                                FormatSqlResponse* response);

  absl::Status RegisterCatalog(const RegisterCatalogRequest& request,
                               RegisterResponse* response);

  absl::Status UnregisterCatalog(int64_t id);

  absl::Status GetLanguageOptions(const LanguageOptionsRequest& request,
                                  LanguageOptionsProto* response);

  absl::Status GetAnalyzerOptions(const AnalyzerOptionsRequest& request,
                                  AnalyzerOptionsProto* response);

  absl::Status Parse(const ParseRequest& request, ParseResponse* response);

  absl::Status ParseStatementImpl(const ParseRequest& request,
                                  ParseResponse* response,
                                  ParserOptions& parser_options);

  absl::Status ParseScriptImpl(const ParseRequest& request,
                               ParseResponse* response,
                               ParserOptions& parser_options);

 protected:
  // Fetches the descriptor pools for the given descriptor_pool_list.
  // descriptor_pools is a view into pool_states_out, and is returned as a
  // convenience for calls into the google Deserialize calls..
  // This will _not_ register the returned states, although it will retrieve
  // states based on registered_id as necessary.
  absl::Status GetDescriptorPools(
      const DescriptorPoolListProto& descriptor_pool_list,
      std::vector<std::shared_ptr<RegisteredDescriptorPoolState>>&
          pool_states_out,
      std::vector<const google::protobuf::DescriptorPool*>& descriptor_pools);

  // Registers each entry in <descriptor_pool_states> if not already registered
  // and returns a list of the newly registered objects in
  // <owned_descriptor_pool_ids>.
  // Also sets <descriptor_pool_id_list> to the appropriate ids as a
  // convenience.
  absl::Status RegisterNewDescriptorPools(
      std::vector<std::shared_ptr<RegisteredDescriptorPoolState>>&
          descriptor_pool_states,
      absl::flat_hash_set<int64_t>& registered_descriptor_pool_ids,
      DescriptorPoolIdList& descriptor_pool_id_list);

  template <typename RequestProto>
  absl::Status GetCatalogState(
      const RequestProto& request,
      const google::protobuf::Map<std::string, TableContent>& tables_contents,
      const std::vector<const google::protobuf::DescriptorPool*>& pools,
      std::shared_ptr<RegisteredCatalogState>& state);

  void CleanupDescriptorPools(
      absl::flat_hash_set<int64_t>* descriptor_pool_ids);

  void CleanupCatalog(std::optional<int64_t>* catalog_id);

  // If <options_proto> requests a constant evaluator, creates one, sets it on
  // <options> and returns it (the caller keeps it alive for as long as
  // <options> is used); otherwise returns nullptr.
  //
  // Evaluating constants requires the evaluator, which this analysis-only
  // class does not depend on, so this implementation returns an error when a
  // constant evaluator is requested. GoogleSqlLocalServiceImpl overrides it
  // with an evaluator-backed implementation.
  virtual absl::StatusOr<std::unique_ptr<const ConstantEvaluator>>
  MaybeCreateConstantEvaluator(const AnalyzerOptionsProto& options_proto,
                               AnalyzerOptions* options);

  // For testing.
  size_t NumRegisteredDescriptorPools() const;
  size_t NumRegisteredCatalogs() const;

  std::unique_ptr<RegisteredDescriptorPoolPool> registered_descriptor_pools_;
  std::unique_ptr<RegisteredCatalogPool> registered_catalogs_;
};

template <typename RequestProto>
absl::Status GoogleSqlLocalServiceAnalysisImpl::GetCatalogState(
    const RequestProto& request,
    const google::protobuf::Map<std::string, TableContent>& tables_contents,
    const std::vector<const google::protobuf::DescriptorPool*>& pools,
    std::shared_ptr<RegisteredCatalogState>& state) {
  if (request.has_registered_catalog_id()) {
    // At the moment there is no support for updating the tables' contents
    // of a registered catalog
    if (!tables_contents.empty()) {
      return MakeSqlError() << "Modifying the content of a registered catalog "
                               "is not supported";
    }
    int64_t id = request.registered_catalog_id();
    state = registered_catalogs_->Get(id);
    if (state == nullptr) {
      return MakeSqlError() << "Registered catalog " << id << " unknown.";
    }
  } else {
    GOOGLESQL_ASSIGN_OR_RETURN(state,
                     RegisteredCatalogState::Create(request.simple_catalog(),
                                                    tables_contents, pools));
  }
  return absl::OkStatus();
}

}  // namespace local_service
}  // namespace googlesql

#endif  // GOOGLESQL_LOCAL_SERVICE_LOCAL_SERVICE_ANALYSIS_H_
