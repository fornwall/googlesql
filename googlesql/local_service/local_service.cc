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

#include "googlesql/local_service/local_service.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "googlesql/common/errors.h"
#include "googlesql/local_service/local_service.pb.h"
#include "googlesql/local_service/local_service_analysis.h"
#include "googlesql/local_service/state.h"
#include "googlesql/public/analyzer.h"
#include "googlesql/public/constant_evaluator.h"
#include "googlesql/public/evaluator.h"
#include "googlesql/public/evaluator_table_iterator.h"
#include "googlesql/public/prepared_expression_constant_evaluator.h"
#include "googlesql/public/simple_catalog.h"
#include "googlesql/public/simple_table.pb.h"
#include "googlesql/public/type.h"
#include "googlesql/public/type.pb.h"
#include "googlesql/public/value.h"
#include "googlesql/public/value.pb.h"
#include "absl/cleanup/cleanup.h"
#include "absl/container/flat_hash_set.h"
#include "absl/functional/bind_front.h"
#include "absl/memory/memory.h"
#include "absl/status/status.h"
#include "googlesql/base/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/string_view.h"
#include "absl/types/optional.h"
#include "googlesql/base/map_util.h"
#include "googlesql/base/ret_check.h"
#include "googlesql/base/status_builder.h"

namespace googlesql {
namespace local_service {

using google::protobuf::RepeatedPtrField;

namespace {

template <typename ParamT>
absl::Status RepeatedParametersToMap(const RepeatedPtrField<ParamT>& params,
                                     const QueryParametersMap& types,
                                     ParameterValueMap* map) {
  for (const auto& param : params) {
    std::string name = absl::AsciiStrToLower(param.name());
    const Type* type = googlesql_base::FindPtrOrNull(types, name);
    GOOGLESQL_RET_CHECK(type != nullptr) << "Type not found for '" << name << "'";
    auto result = Value::Deserialize(param.value(), type);
    GOOGLESQL_RETURN_IF_ERROR(result.status());
    (*map)[name] = result.value();
  }

  return absl::OkStatus();
}

absl::Status SerializeTypeUsingExistingPools(
    const Type* type, const std::vector<const google::protobuf::DescriptorPool*>& pools,
    TypeProto* type_proto) {
  FileDescriptorSetMap file_descriptor_set_map;
  PopulateExistingPoolsToFileDescriptorSetMap(pools, &file_descriptor_set_map);

  GOOGLESQL_RETURN_IF_ERROR(type->SerializeToProtoAndDistinctFileDescriptors(
      type_proto, &file_descriptor_set_map));

  GOOGLESQL_RET_CHECK_EQ(pools.size(), file_descriptor_set_map.size())
      << type->DebugString(true)
      << " uses unknown DescriptorPool, this shouldn't happen.";
  return absl::OkStatus();
}

absl::Status SerializeColumnUsingExistingPools(
    PreparedQueryBase::NameAndType column,
    const std::vector<const google::protobuf::DescriptorPool*>& pools,
    SimpleColumnProto* column_proto) {
  FileDescriptorSetMap file_descriptor_set_map;
  PopulateExistingPoolsToFileDescriptorSetMap(pools, &file_descriptor_set_map);

  column_proto->Clear();
  column_proto->set_name(column.first);
  GOOGLESQL_RETURN_IF_ERROR(column.second->SerializeToProtoAndDistinctFileDescriptors(
      column_proto->mutable_type(), &file_descriptor_set_map));
  column_proto->set_is_pseudo_column(false);
  column_proto->set_is_writable_column(true);

  GOOGLESQL_RET_CHECK_EQ(pools.size(), file_descriptor_set_map.size())
      << column.first << " uses unknown DescriptorPool, this shouldn't happen.";
  return absl::OkStatus();
}

absl::StatusOr<EvaluateModifyResponse::Row::Operation> SerializeModifyOperation(
    const EvaluatorTableModifyIterator::Operation operation) {
  switch (operation) {
    case EvaluatorTableModifyIterator::Operation::kDelete:
      return EvaluateModifyResponse::Row::DELETE;
    case EvaluatorTableModifyIterator::Operation::kInsert:
      return EvaluateModifyResponse::Row::INSERT;
    case EvaluatorTableModifyIterator::Operation::kUpdate:
      return EvaluateModifyResponse::Row::UPDATE;
    default:
      return ::googlesql_base::InvalidArgumentErrorBuilder()
             << "Unknown Modify operation";
  }
}

}  // namespace

static std::unique_ptr<const ConstantEvaluator> MaybeSetConstantEvaluator(
    const AnalyzerOptionsProto& options_proto, AnalyzerOptions* options,
    EvaluatorOptions evaluator_options) {
  std::unique_ptr<PreparedExpressionConstantEvaluator> constant_evaluator;
  if (options_proto.use_constant_evaluator()) {
    constant_evaluator = std::make_unique<PreparedExpressionConstantEvaluator>(
        evaluator_options, options->language());
    options->set_constant_evaluator(constant_evaluator.get());
  }
  return constant_evaluator;
}

class InternalPreparedExpressionState : public GenericState {
 public:
  InternalPreparedExpressionState() = delete;
  InternalPreparedExpressionState(const InternalPreparedExpressionState&) =
      delete;
  InternalPreparedExpressionState& operator=(
      const InternalPreparedExpressionState&) = delete;

  static absl::StatusOr<std::unique_ptr<InternalPreparedExpressionState>>
  CreateAndPrepareExpression(
      absl::string_view sql, const AnalyzerOptionsProto& options_proto,
      const std::vector<const google::protobuf::DescriptorPool*>& pools,
      SimpleCatalog* catalog,
      absl::flat_hash_set<int64_t> owned_descriptor_pool_ids = {},
      std::optional<int64_t> owned_catalog_id = std::nullopt) {
    auto type_factory = std::make_unique<TypeFactory>();
    auto options = std::make_unique<AnalyzerOptions>();

    GOOGLESQL_RETURN_IF_ERROR(AnalyzerOptions::Deserialize(
        options_proto, pools, type_factory.get(), options.get()));
    EvaluatorOptions evaluator_options;
    evaluator_options.type_factory = type_factory.get();
    evaluator_options.default_time_zone = options->default_time_zone();
    std::unique_ptr<const ConstantEvaluator> constant_evaluator =
        MaybeSetConstantEvaluator(options_proto, options.get(),
                                  evaluator_options);
    auto exp = std::make_unique<PreparedExpression>(sql, evaluator_options);
    GOOGLESQL_RETURN_IF_ERROR(exp->Prepare(*options, catalog));
    return absl::WrapUnique(new InternalPreparedExpressionState(
        std::move(type_factory), std::move(options), std::move(exp),
        std::move(constant_evaluator), std::move(owned_descriptor_pool_ids),
        owned_catalog_id));
  }

  const PreparedExpression* GetExpression() const { return expression_.get(); }

  const AnalyzerOptions& GetAnalyzerOptions() const { return *options_; }

  absl::flat_hash_set<int64_t> owned_descriptor_pool_ids() const {
    return owned_descriptor_pool_ids_;
  }

  std::optional<int64_t> owned_catalog_id() const { return owned_catalog_id_; }

 private:
  InternalPreparedExpressionState(
      std::unique_ptr<const TypeFactory> factory,
      std::unique_ptr<const AnalyzerOptions> options,
      std::unique_ptr<const PreparedExpression> expression,
      std::unique_ptr<const ConstantEvaluator> constant_evaluator,
      absl::flat_hash_set<int64_t> owned_descriptor_pool_ids,
      std::optional<int64_t> owned_catalog_id)
      : factory_(std::move(factory)),
        options_(std::move(options)),
        expression_(std::move(expression)),
        constant_evaluator_(std::move(constant_evaluator)),
        owned_descriptor_pool_ids_(std::move(owned_descriptor_pool_ids)),
        owned_catalog_id_(owned_catalog_id) {}

  const std::unique_ptr<const TypeFactory> factory_;
  const std::unique_ptr<const AnalyzerOptions> options_;
  const std::unique_ptr<const PreparedExpression> expression_;
  const std::unique_ptr<const ConstantEvaluator> constant_evaluator_;
  // Descriptor pools that are owned by this PreparedExpression, and should
  // be deleted when this object is deleted.
  const absl::flat_hash_set<int64_t> owned_descriptor_pool_ids_;
  const std::optional<int64_t> owned_catalog_id_;
};

class PreparedExpressionPool
    : public SharedStatePool<InternalPreparedExpressionState> {};

class InternalPreparedQueryState : public GenericState {
 public:
  InternalPreparedQueryState() = delete;
  InternalPreparedQueryState(const InternalPreparedQueryState&) = delete;
  InternalPreparedQueryState& operator=(const InternalPreparedQueryState&) =
      delete;

  static absl::StatusOr<std::unique_ptr<InternalPreparedQueryState>>
  CreateAndPrepareQuery(
      absl::string_view sql, const AnalyzerOptionsProto& options_proto,
      const std::vector<const google::protobuf::DescriptorPool*>& pools,
      SimpleCatalog* catalog,
      absl::flat_hash_set<int64_t> owned_descriptor_pool_ids = {},
      std::optional<int64_t> owned_catalog_id = std::nullopt) {
    auto type_factory = std::make_unique<TypeFactory>();
    auto options = std::make_unique<AnalyzerOptions>();

    GOOGLESQL_RETURN_IF_ERROR(AnalyzerOptions::Deserialize(
        options_proto, pools, type_factory.get(), options.get()));
    EvaluatorOptions evaluator_options;
    evaluator_options.type_factory = type_factory.get();
    evaluator_options.default_time_zone = options->default_time_zone();
    std::unique_ptr<const ConstantEvaluator> constant_evaluator =
        MaybeSetConstantEvaluator(options_proto, options.get(),
                                  evaluator_options);
    auto query = std::make_unique<PreparedQuery>(sql, evaluator_options);
    GOOGLESQL_RETURN_IF_ERROR(query->Prepare(*options, catalog));
    return absl::WrapUnique(new InternalPreparedQueryState(
        std::move(type_factory), std::move(options), std::move(query),
        std::move(constant_evaluator), std::move(owned_descriptor_pool_ids),
        owned_catalog_id));
  }

  const PreparedQuery* GetQuery() const { return query_.get(); }

  const AnalyzerOptions& GetAnalyzerOptions() const { return *options_; }

  absl::flat_hash_set<int64_t> owned_descriptor_pool_ids() const {
    return owned_descriptor_pool_ids_;
  }

  std::optional<int64_t> owned_catalog_id() const { return owned_catalog_id_; }

 private:
  InternalPreparedQueryState(
      std::unique_ptr<const TypeFactory> factory,
      std::unique_ptr<const AnalyzerOptions> options,
      std::unique_ptr<const PreparedQuery> query,
      std::unique_ptr<const ConstantEvaluator> constant_evaluator,
      absl::flat_hash_set<int64_t> owned_descriptor_pool_ids,
      std::optional<int64_t> owned_catalog_id)
      : factory_(std::move(factory)),
        options_(std::move(options)),
        query_(std::move(query)),
        constant_evaluator_(std::move(constant_evaluator)),
        owned_descriptor_pool_ids_(std::move(owned_descriptor_pool_ids)),
        owned_catalog_id_(owned_catalog_id) {}

  const std::unique_ptr<const TypeFactory> factory_;
  const std::unique_ptr<const AnalyzerOptions> options_;
  const std::unique_ptr<const PreparedQuery> query_;
  const std::unique_ptr<const ConstantEvaluator> constant_evaluator_;
  // Descriptor pools that are owned by this PreparedQuery, and should
  // be deleted when this object is deleted.
  const absl::flat_hash_set<int64_t> owned_descriptor_pool_ids_;
  const std::optional<int64_t> owned_catalog_id_;
};

class PreparedQueryPool : public SharedStatePool<InternalPreparedQueryState> {};

class InternalPreparedModifyState : public GenericState {
 public:
  InternalPreparedModifyState() = delete;
  InternalPreparedModifyState(const InternalPreparedModifyState&) = delete;
  InternalPreparedModifyState& operator=(const InternalPreparedModifyState&) =
      delete;

  static absl::StatusOr<std::unique_ptr<InternalPreparedModifyState>>
  CreateAndPrepareModify(
      absl::string_view sql, const AnalyzerOptionsProto& options_proto,
      const std::vector<const google::protobuf::DescriptorPool*>& pools,
      SimpleCatalog* catalog,
      absl::flat_hash_set<int64_t> owned_descriptor_pool_ids = {},
      std::optional<int64_t> owned_catalog_id = std::nullopt) {
    auto type_factory = std::make_unique<TypeFactory>();
    auto options = std::make_unique<AnalyzerOptions>();

    GOOGLESQL_RETURN_IF_ERROR(AnalyzerOptions::Deserialize(
        options_proto, pools, type_factory.get(), options.get()));
    EvaluatorOptions evaluator_options;
    evaluator_options.type_factory = type_factory.get();
    evaluator_options.default_time_zone = options->default_time_zone();
    std::unique_ptr<const ConstantEvaluator> constant_evaluator =
        MaybeSetConstantEvaluator(options_proto, options.get(),
                                  evaluator_options);
    auto modify = std::make_unique<PreparedModify>(sql, evaluator_options);
    GOOGLESQL_RETURN_IF_ERROR(modify->Prepare(*options, catalog));
    return absl::WrapUnique(new InternalPreparedModifyState(
        std::move(type_factory), std::move(options), std::move(modify),
        std::move(constant_evaluator), std::move(owned_descriptor_pool_ids),
        owned_catalog_id));
  }

  PreparedModify* GetModify() { return modify_.get(); }

  const AnalyzerOptions& GetAnalyzerOptions() const { return *options_; }

  absl::flat_hash_set<int64_t> owned_descriptor_pool_ids() const {
    return owned_descriptor_pool_ids_;
  }

  std::optional<int64_t> owned_catalog_id() const { return owned_catalog_id_; }

 private:
  InternalPreparedModifyState(
      std::unique_ptr<const TypeFactory> factory,
      std::unique_ptr<const AnalyzerOptions> options,
      std::unique_ptr<PreparedModify> modify,
      std::unique_ptr<const ConstantEvaluator> constant_evaluator,
      absl::flat_hash_set<int64_t> owned_descriptor_pool_ids,
      std::optional<int64_t> owned_catalog_id)
      : factory_(std::move(factory)),
        options_(std::move(options)),
        modify_(std::move(modify)),
        constant_evaluator_(std::move(constant_evaluator)),
        owned_descriptor_pool_ids_(std::move(owned_descriptor_pool_ids)),
        owned_catalog_id_(owned_catalog_id) {}

  const std::unique_ptr<const TypeFactory> factory_;
  const std::unique_ptr<const AnalyzerOptions> options_;
  const std::unique_ptr<PreparedModify> modify_;
  const std::unique_ptr<const ConstantEvaluator> constant_evaluator_;
  // Descriptor pools that are owned by this PreparedModify, and should
  // be deleted when this object is deleted.
  const absl::flat_hash_set<int64_t> owned_descriptor_pool_ids_;
  const std::optional<int64_t> owned_catalog_id_;
};

class PreparedModifyPool : public SharedStatePool<InternalPreparedModifyState> {
};

GoogleSqlLocalServiceImpl::GoogleSqlLocalServiceImpl()
    : prepared_expressions_(new PreparedExpressionPool()),
      prepared_queries_(new PreparedQueryPool()),
      prepared_modifies_(new PreparedModifyPool()) {}

GoogleSqlLocalServiceImpl::~GoogleSqlLocalServiceImpl() = default;

absl::StatusOr<std::unique_ptr<const ConstantEvaluator>>
GoogleSqlLocalServiceImpl::MaybeCreateConstantEvaluator(
    const AnalyzerOptionsProto& options_proto, AnalyzerOptions* options) {
  return MaybeSetConstantEvaluator(options_proto, options, EvaluatorOptions{});
}

absl::Status GoogleSqlLocalServiceImpl::Prepare(const PrepareRequest& request,
                                                PrepareResponse* response) {
  return PrepareImpl(request, {}, *prepared_expressions_, response);
}

template <>
absl::Status GoogleSqlLocalServiceImpl::CreateAndPrepare(
    absl::string_view sql, const AnalyzerOptionsProto& options,
    std::shared_ptr<RegisteredCatalogState> catalog_state,
    std::vector<const google::protobuf::DescriptorPool*> pools,
    absl::flat_hash_set<int64_t> owned_descriptor_pool_ids,
    std::optional<int64_t> owned_catalog_id,
    std::shared_ptr<InternalPreparedExpressionState>& internal_state) {
  GOOGLESQL_ASSIGN_OR_RETURN(
      internal_state,
      InternalPreparedExpressionState::CreateAndPrepareExpression(
          sql, options, pools,
          catalog_state != nullptr ? catalog_state->GetCatalog() : nullptr,
          owned_descriptor_pool_ids, owned_catalog_id));
  return absl::OkStatus();
}

template <>
absl::Status GoogleSqlLocalServiceImpl::RegisterPrepared(
    const bool should_register_prepared,
    std::shared_ptr<InternalPreparedExpressionState> internal_state,
    SharedStatePool<InternalPreparedExpressionState>& prepared_statements_pool,
    const std::vector<const google::protobuf::DescriptorPool*>& pools,
    PreparedState* response_state) {
  const PreparedExpression* exp = internal_state->GetExpression();

  GOOGLESQL_RETURN_IF_ERROR(SerializeTypeUsingExistingPools(
      exp->output_type(), pools, response_state->mutable_output_type()));

  GOOGLESQL_ASSIGN_OR_RETURN(auto columns, exp->GetReferencedColumns());
  for (const std::string& column_name : columns) {
    response_state->add_referenced_columns(column_name);
  }

  GOOGLESQL_ASSIGN_OR_RETURN(auto parameters, exp->GetReferencedParameters());
  for (const std::string& parameter_name : parameters) {
    response_state->add_referenced_parameters(parameter_name);
  }

  GOOGLESQL_ASSIGN_OR_RETURN(auto parameter_count, exp->GetPositionalParameterCount());
  response_state->set_positional_parameter_count(parameter_count);

  if (should_register_prepared) {
    int64_t id = prepared_statements_pool.Register(internal_state);
    GOOGLESQL_RET_CHECK_NE(-1, id)
        << "Failed to register prepared state, this shouldn't happen.";
    response_state->set_prepared_expression_id(id);
  }

  if (response_state->descriptor_pool_id_list().registered_ids_size() == 0) {
    response_state->clear_descriptor_pool_id_list();
  }

  return absl::OkStatus();
}

absl::Status GoogleSqlLocalServiceImpl::PrepareQuery(
    const PrepareQueryRequest& request, PrepareQueryResponse* response) {
  return PrepareImpl(request, request.table_content(), *prepared_queries_,
                     response);
}

template <>
absl::Status GoogleSqlLocalServiceImpl::CreateAndPrepare(
    absl::string_view sql, const AnalyzerOptionsProto& options,
    std::shared_ptr<RegisteredCatalogState> catalog_state,
    std::vector<const google::protobuf::DescriptorPool*> pools,
    absl::flat_hash_set<int64_t> owned_descriptor_pool_ids,
    std::optional<int64_t> owned_catalog_id,
    std::shared_ptr<InternalPreparedQueryState>& internal_state) {
  GOOGLESQL_ASSIGN_OR_RETURN(
      internal_state,
      InternalPreparedQueryState::CreateAndPrepareQuery(
          sql, options, pools,
          catalog_state != nullptr ? catalog_state->GetCatalog() : nullptr,
          owned_descriptor_pool_ids, owned_catalog_id));
  return absl::OkStatus();
}

template <>
absl::Status GoogleSqlLocalServiceImpl::RegisterPrepared(
    const bool should_register_prepared,
    std::shared_ptr<InternalPreparedQueryState> internal_state,
    SharedStatePool<InternalPreparedQueryState>& prepared_statements_pool,
    const std::vector<const google::protobuf::DescriptorPool*>& pools,
    PreparedQueryState* response_state) {
  const PreparedQuery* query = internal_state->GetQuery();

  for (const PreparedQueryBase::NameAndType& column : query->GetColumns()) {
    GOOGLESQL_RETURN_IF_ERROR(SerializeColumnUsingExistingPools(
        column, pools, response_state->add_columns()));
  }

  GOOGLESQL_ASSIGN_OR_RETURN(auto parameters, query->GetReferencedParameters());
  for (const std::string& parameter_name : parameters) {
    response_state->add_referenced_parameters(parameter_name);
  }

  GOOGLESQL_ASSIGN_OR_RETURN(auto parameter_count, query->GetPositionalParameterCount());
  response_state->set_positional_parameter_count(parameter_count);

  if (should_register_prepared) {
    int64_t id = prepared_statements_pool.Register(internal_state);
    GOOGLESQL_RET_CHECK_NE(-1, id)
        << "Failed to register prepared state, this shouldn't happen.";
    response_state->set_prepared_query_id(id);
  }

  if (response_state->descriptor_pool_id_list().registered_ids_size() == 0) {
    response_state->clear_descriptor_pool_id_list();
  }

  return absl::OkStatus();
}

absl::Status GoogleSqlLocalServiceImpl::PrepareModify(
    const PrepareModifyRequest& request, PrepareModifyResponse* response) {
  return PrepareImpl(request, request.table_content(), *prepared_modifies_,
                     response);
}

template <>
absl::Status GoogleSqlLocalServiceImpl::CreateAndPrepare(
    absl::string_view sql, const AnalyzerOptionsProto& options,
    std::shared_ptr<RegisteredCatalogState> catalog_state,
    std::vector<const google::protobuf::DescriptorPool*> pools,
    absl::flat_hash_set<int64_t> owned_descriptor_pool_ids,
    std::optional<int64_t> owned_catalog_id,
    std::shared_ptr<InternalPreparedModifyState>& internal_state) {
  GOOGLESQL_ASSIGN_OR_RETURN(
      internal_state,
      InternalPreparedModifyState::CreateAndPrepareModify(
          sql, options, pools,
          catalog_state != nullptr ? catalog_state->GetCatalog() : nullptr,
          owned_descriptor_pool_ids, owned_catalog_id));
  return absl::OkStatus();
}

template <>
absl::Status GoogleSqlLocalServiceImpl::RegisterPrepared(
    const bool should_register_prepared,
    std::shared_ptr<InternalPreparedModifyState> internal_state,
    SharedStatePool<InternalPreparedModifyState>& prepared_statements_pool,
    const std::vector<const google::protobuf::DescriptorPool*>& pools,
    PreparedModifyState* response_state) {
  const PreparedModify* modify = internal_state->GetModify();

  GOOGLESQL_ASSIGN_OR_RETURN(auto parameters, modify->GetReferencedParameters());
  for (const std::string& parameter_name : parameters) {
    response_state->add_referenced_parameters(parameter_name);
  }

  GOOGLESQL_ASSIGN_OR_RETURN(auto parameter_count, modify->GetPositionalParameterCount());
  response_state->set_positional_parameter_count(parameter_count);

  if (should_register_prepared) {
    int64_t id = prepared_statements_pool.Register(internal_state);
    GOOGLESQL_RET_CHECK_NE(-1, id)
        << "Failed to register prepared state, this shouldn't happen.";
    response_state->set_prepared_modify_id(id);
  }

  if (response_state->descriptor_pool_id_list().registered_ids_size() == 0) {
    response_state->clear_descriptor_pool_id_list();
  }

  return absl::OkStatus();
}

template <typename RequestT, typename ResponseT, typename InternalStateT>
absl::Status GoogleSqlLocalServiceImpl::PrepareImpl(
    const RequestT& request,
    const google::protobuf::Map<std::string, TableContent>& tables_contents,
    SharedStatePool<InternalStateT>& prepared_statements_pool,
    ResponseT* response) {
  std::shared_ptr<RegisteredCatalogState> catalog_state;
  std::vector<const google::protobuf::DescriptorPool*> pools;

  std::vector<std::shared_ptr<RegisteredDescriptorPoolState>>
      descriptor_pool_states;
  GOOGLESQL_RETURN_IF_ERROR(GetDescriptorPools(request.descriptor_pool_list(),
                                     descriptor_pool_states, pools));

  absl::flat_hash_set<int64_t> owned_descriptor_pool_ids;
  // On error, make sure we don't leak any registered descriptor pools.
  auto descriptor_pool_cleanup = absl::MakeCleanup(
      absl::bind_front(&GoogleSqlLocalServiceImpl::CleanupDescriptorPools, this,
                       &owned_descriptor_pool_ids));
  GOOGLESQL_RETURN_IF_ERROR(RegisterNewDescriptorPools(
      descriptor_pool_states, owned_descriptor_pool_ids,
      *(response->mutable_prepared()->mutable_descriptor_pool_id_list())));

  GOOGLESQL_RETURN_IF_ERROR(
      GetCatalogState(request, tables_contents, pools, catalog_state));

  std::optional<int64_t> owned_catalog_id;
  auto catalog_cleanup = absl::MakeCleanup(absl::bind_front(
      &GoogleSqlLocalServiceImpl::CleanupCatalog, this, &owned_catalog_id));

  if (catalog_state != nullptr && !catalog_state->IsRegistered()) {
    owned_catalog_id = registered_catalogs_->Register(catalog_state);
    GOOGLESQL_RET_CHECK_NE(-1, owned_catalog_id.value())
        << "Failed to register catalog, this shouldn't happen";
  }

  std::shared_ptr<InternalStateT> internal_state;
  GOOGLESQL_RETURN_IF_ERROR(CreateAndPrepare(
      request.sql(), request.options(), catalog_state, pools,
      owned_descriptor_pool_ids, owned_catalog_id, internal_state));

  GOOGLESQL_RETURN_IF_ERROR(RegisterPrepared(
      /*should_register_prepared=*/true, internal_state,
      prepared_statements_pool, pools, response->mutable_prepared()));

  // No errors, caller is now responsible for the prepared expression and
  // therefore any owned descriptor pools.
  std::move(catalog_cleanup).Cancel();
  std::move(descriptor_pool_cleanup).Cancel();
  return absl::OkStatus();
}

absl::Status GoogleSqlLocalServiceImpl::Unprepare(int64_t id) {
  return UnprepareImpl(*prepared_expressions_, id, "expression");
}

absl::Status GoogleSqlLocalServiceImpl::UnprepareQuery(int64_t id) {
  return UnprepareImpl(*prepared_queries_, id, "query");
}

absl::Status GoogleSqlLocalServiceImpl::UnprepareModify(int64_t id) {
  return UnprepareImpl(*prepared_modifies_, id, "modify");
}

template <typename InternalStateT>
absl::Status GoogleSqlLocalServiceImpl::UnprepareImpl(
    SharedStatePool<InternalStateT>& prepared_statements_pool, int64_t id,
    absl::string_view statement_type) {
  std::shared_ptr<InternalStateT> state = prepared_statements_pool.Get(id);
  if (state == nullptr) {
    return MakeSqlError() << "Unknown prepared " << statement_type
                          << " ID: " << id;
  }

  // This will only capture the 'last' error we encounter, but since any error
  // would indicate some sort of horrible internal state error, that's
  // probably okay.
  absl::Status status;
  for (int64_t pool_id : state->owned_descriptor_pool_ids()) {
    if (!registered_descriptor_pools_->Delete(pool_id)) {
      status = MakeSqlError() << "Unknown descriptor pool ID: " << pool_id;
    }
  }
  if (state->owned_catalog_id().has_value()) {
    int64_t owned_catalog_id = state->owned_catalog_id().value();
    if (!registered_catalogs_->Delete(owned_catalog_id)) {
      status = MakeSqlError() << "Unknown catalog ID: " << owned_catalog_id;
    }
  }

  if (!prepared_statements_pool.Delete(id)) {
    status = MakeSqlError()
             << "Unknown prepared " << statement_type << " ID: " << id;
  }
  return status;
}

// NOTE: This Evaluate() API which is being used to evaluate
// prepared expressions is the only Evaluate API that, when it runs,
// it registers the prepared expression and its owned descriptor pools.
// The other 2 Evaluate APIs (EvaluateQuery and EvaluateModify) do not register
// any entities on the service side and this is the original intended behavior
// for all 3 Evaluate APIs.
// Once it's been decided to correct the behavior of this API, the code within
// this method can be replaced with a call to the EvaluateImpl() API and
// the EvaluatePreparedExpression() method should be renamed to EvaluatePrepared
absl::Status GoogleSqlLocalServiceImpl::Evaluate(const EvaluateRequest& request,
                                                 EvaluateResponse* response) {
  bool prepared = request.has_prepared_expression_id();
  std::shared_ptr<InternalPreparedExpressionState> state;
  std::vector<const google::protobuf::DescriptorPool*> pools;
  std::vector<std::shared_ptr<RegisteredDescriptorPoolState>>
      descriptor_pool_states;
  absl::flat_hash_set<int64_t> owned_descriptor_pool_ids;
  // On error, make sure we don't leak any registered descriptor pools.
  auto descriptor_pool_cleanup = absl::MakeCleanup(
      absl::bind_front(&GoogleSqlLocalServiceImpl::CleanupDescriptorPools, this,
                       &owned_descriptor_pool_ids));
  if (prepared) {
    // Descriptor pools should only be transmitted during prepare (or the
    // the first call to evaluate, which is implicitly a Prepare).
    GOOGLESQL_RET_CHECK_EQ(request.descriptor_pool_list().definitions_size(), 0);
    int64_t id = request.prepared_expression_id();
    state = prepared_expressions_->Get(id);
    if (state == nullptr) {
      return MakeSqlError() << "Prepared expression " << id << " unknown.";
    }
  } else {
    GOOGLESQL_RETURN_IF_ERROR(GetDescriptorPools(request.descriptor_pool_list(),
                                       descriptor_pool_states, pools));
    GOOGLESQL_RETURN_IF_ERROR(RegisterNewDescriptorPools(
        descriptor_pool_states, owned_descriptor_pool_ids,
        *(response->mutable_prepared()->mutable_descriptor_pool_id_list())));
    GOOGLESQL_ASSIGN_OR_RETURN(
        state, InternalPreparedExpressionState::CreateAndPrepareExpression(
                   request.sql(), request.options(), pools,
                   /*catalog=*/nullptr, owned_descriptor_pool_ids,
                   /*owned_catalog_id=*/std::nullopt));
  }

  GOOGLESQL_RETURN_IF_ERROR(EvaluatePreparedExpression(request, state.get(), response));

  if (!prepared) {
    GOOGLESQL_RETURN_IF_ERROR(RegisterPrepared(
        /*should_register_prepared=*/true, state, *prepared_expressions_, pools,
        response->mutable_prepared()));
  }

  // No errors, caller is now responsible for the prepared expression and
  // therefore any owned descriptor pools.
  std::move(descriptor_pool_cleanup).Cancel();
  return absl::OkStatus();
}

absl::Status GoogleSqlLocalServiceImpl::EvaluateQuery(
    const EvaluateQueryRequest& request, EvaluateQueryResponse* response) {
  std::optional<int64_t> prepared_query_id_opt =
      request.has_prepared_query_id()
          ? std::optional<int64_t>(request.prepared_query_id())
          : std::nullopt;
  return EvaluateImpl(request, request.table_content(), prepared_query_id_opt,
                      *prepared_queries_, "query", response);
}

absl::Status GoogleSqlLocalServiceImpl::EvaluateModify(
    const EvaluateModifyRequest& request, EvaluateModifyResponse* response) {
  std::optional<int64_t> prepared_modify_id_opt =
      request.has_prepared_modify_id()
          ? std::optional<int64_t>(request.prepared_modify_id())
          : std::nullopt;
  return EvaluateImpl(request, request.table_content(), prepared_modify_id_opt,
                      *prepared_modifies_, "modify", response);
}

template <typename RequestT, typename ResponseT, typename InternalStateT>
absl::Status GoogleSqlLocalServiceImpl::EvaluateImpl(
    const RequestT& request,
    const google::protobuf::Map<std::string, TableContent>& tables_contents,
    std::optional<int64_t>& prepared_statement_id_opt,
    SharedStatePool<InternalStateT>& prepared_statements_pool,
    absl::string_view statement_type, ResponseT* response) {
  std::shared_ptr<InternalStateT> internal_state;

  std::vector<const google::protobuf::DescriptorPool*> pools;
  std::vector<std::shared_ptr<RegisteredDescriptorPoolState>>
      descriptor_pool_states;
  std::shared_ptr<RegisteredCatalogState> catalog_state;

  bool prepared = prepared_statement_id_opt.has_value();
  if (prepared) {
    // At the moment there is no support for updating the tables' contents
    // once the statement has already been prepared
    if (!tables_contents.empty()) {
      return MakeSqlError()
             << "Modifying the content of a catalog of a prepared "
             << statement_type << " is not supported";
    }
    GOOGLESQL_RET_CHECK(tables_contents.empty())
        << "Modifying the content of a catalog of a prepared " << statement_type
        << " is not supported";
    // Descriptor pools should only be transmitted during prepare (or the
    // the first call to evaluate, which is implicitly a Prepare).
    GOOGLESQL_RET_CHECK_EQ(request.descriptor_pool_list().definitions_size(), 0);
    int64_t id = prepared_statement_id_opt.value();
    internal_state = prepared_statements_pool.Get(id);
    if (internal_state == nullptr) {
      return MakeSqlError()
             << "Prepared " << statement_type << " " << id << " unknown.";
    }
  } else {
    GOOGLESQL_RETURN_IF_ERROR(GetDescriptorPools(request.descriptor_pool_list(),
                                       descriptor_pool_states, pools));

    GOOGLESQL_RETURN_IF_ERROR(
        GetCatalogState(request, tables_contents, pools, catalog_state));

    GOOGLESQL_RETURN_IF_ERROR(
        CreateAndPrepare(request.sql(), request.options(), catalog_state, pools,
                         /*owned_descriptor_pool_ids=*/{},
                         /*owned_catalog_id=*/std::nullopt, internal_state));

    GOOGLESQL_RETURN_IF_ERROR(RegisterPrepared(
        /*should_register_prepared=*/false, internal_state,
        prepared_statements_pool, pools, response->mutable_prepared()));
  }

  // When evaluating a prepared query or a prepared modify, the operation could
  // return the Status as Unimplemented in case one of the tables being touched
  // does not have its content set.
  // Here we converting the Unimplemented error into Unimplemented
  // which is more appropriate
  absl::Status evaluate_status =
      EvaluatePrepared(request, internal_state.get(), response);

  if (evaluate_status.code() == absl::StatusCode::kUnimplemented) {
    return googlesql_base::InvalidArgumentErrorBuilder()
           << "One or more tables being queried do(es) not have"
           << " its/their content set. "
           << "[" << evaluate_status.message() << "]";
  }

  return evaluate_status;
}

absl::Status GoogleSqlLocalServiceImpl::EvaluatePreparedExpression(
    const EvaluateRequest& request,
    InternalPreparedExpressionState* internal_state,
    EvaluateResponse* response) {
  const AnalyzerOptions& analyzer_options =
      internal_state->GetAnalyzerOptions();

  ParameterValueMap columns, params;
  GOOGLESQL_RETURN_IF_ERROR(RepeatedParametersToMap(
      request.columns(), analyzer_options.expression_columns(), &columns));
  GOOGLESQL_RETURN_IF_ERROR(RepeatedParametersToMap(
      request.params(), analyzer_options.query_parameters(), &params));

  auto result =
      internal_state->GetExpression()->ExecuteAfterPrepare(columns, params);
  GOOGLESQL_RETURN_IF_ERROR(result.status());

  const Value& value = result.value();
  GOOGLESQL_RETURN_IF_ERROR(value.Serialize(response->mutable_value()));

  return absl::OkStatus();
}

template <>
absl::Status GoogleSqlLocalServiceImpl::EvaluatePrepared(
    const EvaluateQueryRequest& request,
    InternalPreparedQueryState* internal_state,
    EvaluateQueryResponse* response) {
  const AnalyzerOptions& analyzer_options =
      internal_state->GetAnalyzerOptions();

  ParameterValueMap params;
  GOOGLESQL_RETURN_IF_ERROR(RepeatedParametersToMap(
      request.params(), analyzer_options.query_parameters(), &params));

  PreparedQuery::QueryOptions options;
  options.parameters = std::move(params);

  GOOGLESQL_ASSIGN_OR_RETURN(std::unique_ptr<EvaluatorTableIterator> results_iterator,
                   internal_state->GetQuery()->ExecuteAfterPrepare(options));

  TableData* table_data = response->mutable_content()->mutable_table_data();
  while (results_iterator->NextRow()) {
    TableData::Row* row = table_data->add_row();
    for (int i = 0; i < results_iterator->NumColumns(); i++) {
      ValueProto* value = row->add_cell();
      GOOGLESQL_RETURN_IF_ERROR(results_iterator->GetValue(i).Serialize(value));
    }
  }

  return results_iterator->Status();
}

template <>
absl::Status GoogleSqlLocalServiceImpl::EvaluatePrepared(
    const EvaluateModifyRequest& request,
    InternalPreparedModifyState* internal_state,
    EvaluateModifyResponse* response) {
  const AnalyzerOptions& analyzer_options =
      internal_state->GetAnalyzerOptions();

  ParameterValueMap params;
  GOOGLESQL_RETURN_IF_ERROR(RepeatedParametersToMap(
      request.params(), analyzer_options.query_parameters(), &params));

  GOOGLESQL_ASSIGN_OR_RETURN(
      std::unique_ptr<EvaluatorTableModifyIterator> results_iterator,
      internal_state->GetModify()->ExecuteAfterPrepare(params));

  const Table* table = results_iterator->table();
  int num_columns = table->NumColumns();
  uint64_t num_primary_keys =
      table->PrimaryKey().has_value() ? table->PrimaryKey().value().size() : 0;

  response->set_table_name(table->Name());

  while (results_iterator->NextRow()) {
    EvaluateModifyResponse::Row* row = response->add_content();

    GOOGLESQL_ASSIGN_OR_RETURN(auto operation, SerializeModifyOperation(
                                         results_iterator->GetOperation()));
    row->set_operation(operation);

    // If the SQL operation was a DELETE, then the values returned
    // by the iterator are Value::Invalid() which is not serializable and
    // does not have a ValueProto equivalent. So in this case,
    // we are not returning any values. For the rest, INSERT and UPDATE,
    // we return the new or updated values.
    if (results_iterator->GetOperation() !=
        EvaluatorTableModifyIterator::Operation::kDelete) {
      for (int i = 0; i < num_columns; i++) {
        ValueProto* value = row->add_cell();
        GOOGLESQL_RETURN_IF_ERROR(results_iterator->GetColumnValue(i).Serialize(value));
      }
    }

    for (int i = 0; i < num_primary_keys; i++) {
      ValueProto* value = row->add_old_primary_key();
      GOOGLESQL_RETURN_IF_ERROR(
          results_iterator->GetOriginalKeyValue(i).Serialize(value));
    }
  }

  return results_iterator->Status();
}

size_t GoogleSqlLocalServiceImpl::NumSavedPreparedExpression() const {
  return prepared_expressions_->NumSavedStates();
}

size_t GoogleSqlLocalServiceImpl::NumSavedPreparedQueries() const {
  return prepared_queries_->NumSavedStates();
}

size_t GoogleSqlLocalServiceImpl::NumSavedPreparedModifies() const {
  return prepared_modifies_->NumSavedStates();
}

}  // namespace local_service
}  // namespace googlesql
