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

#ifndef GOOGLESQL_LOCAL_SERVICE_LOCAL_SERVICE_H_
#define GOOGLESQL_LOCAL_SERVICE_LOCAL_SERVICE_H_

#include <stddef.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "googlesql/local_service/local_service.pb.h"
#include "googlesql/local_service/local_service_analysis.h"
#include "googlesql/local_service/state.h"
#include "googlesql/proto/options.pb.h"
#include "googlesql/public/analyzer.h"
#include "googlesql/public/evaluator.h"
#include "googlesql/public/parse_resume_location.h"
#include "googlesql/public/parse_resume_location.pb.h"
#include "googlesql/public/simple_catalog.h"
#include "googlesql/public/simple_table.pb.h"
#include "absl/strings/string_view.h"
#include "googlesql/base/status.h"

namespace googlesql {
namespace local_service {

class InternalPreparedExpressionState;
class InternalPreparedModifyState;
class InternalPreparedQueryState;
class PreparedExpressionPool;
class PreparedModifyPool;
class PreparedQueryPool;

// Implementation of GoogleSqlLocalService RPC service.
//
// The analysis-only RPCs (Parse, Analyze, BuildSql, formatting, catalog
// registration, ...) are implemented by GoogleSqlLocalServiceAnalysisImpl;
// this class adds the Prepare/Evaluate/Unprepare RPC families, which depend
// on the reference implementation evaluator.
class GoogleSqlLocalServiceImpl : public GoogleSqlLocalServiceAnalysisImpl {
 public:
  GoogleSqlLocalServiceImpl();
  GoogleSqlLocalServiceImpl(const GoogleSqlLocalServiceImpl&) = delete;
  GoogleSqlLocalServiceImpl& operator=(const GoogleSqlLocalServiceImpl&) =
      delete;
  ~GoogleSqlLocalServiceImpl() override;

  absl::Status Prepare(const PrepareRequest& request,
                       PrepareResponse* response);

  absl::Status Unprepare(int64_t id);

  absl::Status Evaluate(const EvaluateRequest& request,
                        EvaluateResponse* response);

  absl::Status PrepareQuery(const PrepareQueryRequest& request,
                            PrepareQueryResponse* response);

  absl::Status UnprepareQuery(int64_t id);

  absl::Status EvaluateQuery(const EvaluateQueryRequest& request,
                             EvaluateQueryResponse* response);

  absl::Status PrepareModify(const PrepareModifyRequest& request,
                             PrepareModifyResponse* response);

  absl::Status UnprepareModify(int64_t id);

  absl::Status EvaluateModify(const EvaluateModifyRequest& request,
                              EvaluateModifyResponse* response);

 private:
  std::unique_ptr<PreparedExpressionPool> prepared_expressions_;
  std::unique_ptr<PreparedQueryPool> prepared_queries_;
  std::unique_ptr<PreparedModifyPool> prepared_modifies_;

  template <typename InternalStateT>
  absl::Status CreateAndPrepare(
      absl::string_view sql, const AnalyzerOptionsProto& options,
      std::shared_ptr<RegisteredCatalogState> catalog_state,
      std::vector<const google::protobuf::DescriptorPool*> pools,
      absl::flat_hash_set<int64_t> owned_descriptor_pool_ids,
      std::optional<int64_t> owned_catalog_id,
      std::shared_ptr<InternalStateT>& internal_state);

  template <typename ResponseStateT, typename InternalStateT>
  absl::Status RegisterPrepared(
      bool should_register_prepared,
      std::shared_ptr<InternalStateT> internal_state,
      SharedStatePool<InternalStateT>& prepared_statements_pool,
      const std::vector<const google::protobuf::DescriptorPool*>& pools,
      ResponseStateT* response_state);

  template <typename RequestT, typename ResponseT, typename InternalStateT>
  absl::Status PrepareImpl(
      const RequestT& request,
      const ::google::protobuf::Map<std::string, TableContent>& tables_contents,
      SharedStatePool<InternalStateT>& prepared_statements_pool,
      ResponseT* response);

  template <typename InternalStateT>
  absl::Status UnprepareImpl(
      SharedStatePool<InternalStateT>& prepared_statements_pool, int64_t id,
      absl::string_view statement_type);

  template <typename RequestT, typename ResponseT, typename InternalStateT>
  absl::Status EvaluateImpl(
      const RequestT& request,
      const google::protobuf::Map<std::string, TableContent>& tables_contents,
      std::optional<int64_t>& prepared_statement_id_opt,
      SharedStatePool<InternalStateT>& prepared_statements_pool,
      absl::string_view statement_type, ResponseT* response);

  template <typename RequestT, typename ResponseT, typename InternalStateT>
  absl::Status EvaluatePrepared(const RequestT& request,
                                ResponseT* internal_state,
                                InternalStateT* response);

  absl::Status EvaluatePreparedExpression(
      const EvaluateRequest& request,
      InternalPreparedExpressionState* internal_state,
      EvaluateResponse* response);

  // Creates a PreparedExpression-backed constant evaluator when
  // <options_proto> requests one; see the base class declaration.
  absl::StatusOr<std::unique_ptr<const ConstantEvaluator>>
  MaybeCreateConstantEvaluator(const AnalyzerOptionsProto& options_proto,
                               AnalyzerOptions* options) override;

  // For testing.
  size_t NumSavedPreparedExpression() const;
  size_t NumSavedPreparedQueries() const;
  size_t NumSavedPreparedModifies() const;

  friend class GoogleSqlLocalServiceImplTest;
};

}  // namespace local_service
}  // namespace googlesql

#endif  // GOOGLESQL_LOCAL_SERVICE_LOCAL_SERVICE_H_
