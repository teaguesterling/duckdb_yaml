#include "yaml_reader.hpp"
#include <cerrno>
#include <cstdlib>
#include "yaml_types.hpp"
#include "yaml_utils.hpp"
#include "duckdb_compat.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/error_data.hpp"
#include "utf8proc_wrapper.hpp"
#include "duckdb/common/types/value_map.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>

namespace duckdb {

// YAML Type Conversions
// Helper function to detect YAML type.
// Budget-carrying worker: bounds recursion depth and total node expansion so
// deeply-nested or alias-bombed input fails with a clean error instead of a
// stack overflow / exponential blow-up (GHSA-h5hw-g5m6-vmjj).
static LogicalType DetectYAMLTypeImpl(const YAML::Node &node, yaml_utils::YAMLTraversalBudget &budget) {
	if (!node) {
		return LogicalType::VARCHAR;
	}
	yaml_utils::YAMLBudgetScope scope(budget);

	switch (node.Type()) {
	case YAML::NodeType::Scalar: {
		std::string scalar_value = node.Scalar();
		// A quoted scalar is a string, never a null, boolean or number. Like read_json, a string
		// may still be detected as a date, time or timestamp below.
		const bool is_string = yaml_utils::IsStringScalar(node);

		if (!is_string) {
			switch (yaml_utils::ClassifyPlainScalar(scalar_value)) {
			case yaml_utils::YAMLCoreKind::NULL_VALUE:
				return LogicalType::SQLNULL; // Says nothing about the column. See ResolveNullTypes.
			case yaml_utils::YAMLCoreKind::BOOLEAN:
				return LogicalType::BOOLEAN;
			case yaml_utils::YAMLCoreKind::INTEGER: {
				int64_t int_val = 0;
				yaml_utils::ParseCoreInteger(scalar_value, int_val);
				if (int_val >= -128 && int_val <= 127) {
					return LogicalType::TINYINT;
				} else if (int_val >= -32768 && int_val <= 32767) {
					return LogicalType::SMALLINT;
				} else if (int_val >= -2147483648LL && int_val <= 2147483647LL) {
					return LogicalType::INTEGER;
				}
				return LogicalType::BIGINT;
			}
			case yaml_utils::YAMLCoreKind::FLOAT:
				return LogicalType::DOUBLE;
			case yaml_utils::YAMLCoreKind::STRING:
				break;
			}
		} else if (scalar_value.empty()) {
			return LogicalType::VARCHAR;
		}

		// Dates and times are DuckDB's addition to the core schema. Like read_json, a quoted one is still detected.
		if (yaml_utils::IsCanonicalUUID(scalar_value)) {
			return LogicalType::UUID;
		}
		switch (yaml_utils::DetectTemporal(scalar_value).kind) {
		case yaml_utils::YAMLTemporalKind::DATE:
			return LogicalType::DATE;
		case yaml_utils::YAMLTemporalKind::TIME:
			return LogicalType::TIME;
		case yaml_utils::YAMLTemporalKind::TIMESTAMP:
			return LogicalType::TIMESTAMP;
		case yaml_utils::YAMLTemporalKind::TIMESTAMP_TZ:
			return LogicalType::TIMESTAMP_TZ;
		case yaml_utils::YAMLTemporalKind::NONE:
			break;
		}

		return LogicalType::VARCHAR;
	}
	case YAML::NodeType::Sequence: {
		if (node.size() == 0) {
			return LogicalType::LIST(LogicalType::VARCHAR);
		}

		// For mixed-type sequences, we need to check all elements to determine the common type
		LogicalType common_type = LogicalType::VARCHAR;
		bool first_element = true;

		for (size_t idx = 0; idx < node.size(); idx++) {
			LogicalType element_type = DetectYAMLTypeImpl(node[idx], budget);

			if (first_element || common_type.id() == LogicalTypeId::SQLNULL) {
				common_type = element_type;
				first_element = false;
			} else if (element_type.id() == LogicalTypeId::SQLNULL) {
				continue;
			} else if (common_type.id() == element_type.id()) {
				// If both are structs, merge their fields to handle optional fields
				if (common_type.id() == LogicalTypeId::STRUCT) {
					common_type = YAMLReader::MergeStructTypes(common_type, element_type);
				}
				// If both are lists, recursively merge the child types
				else if (common_type.id() == LogicalTypeId::LIST) {
					auto common_child = ListType::GetChildType(common_type);
					auto element_child = ListType::GetChildType(element_type);
					if (common_child.id() == LogicalTypeId::STRUCT && element_child.id() == LogicalTypeId::STRUCT) {
						common_type = LogicalType::LIST(YAMLReader::MergeStructTypes(common_child, element_child));
					}
				}
				continue; // Keep checking
			} else if ((common_type.HasAlias() && common_type.GetAlias() == "yaml" &&
			            element_type.id() == LogicalTypeId::STRUCT) ||
			           (element_type.HasAlias() && element_type.GetAlias() == "yaml" &&
			            common_type.id() == LogicalTypeId::STRUCT)) {
				// Handle empty maps (yaml type) mixed with structs (issue #33)
				// Empty maps can be converted to empty struct values, so use the struct type
				if (common_type.id() == LogicalTypeId::STRUCT) {
					// common_type is already STRUCT, keep it
					continue;
				} else {
					// element_type is STRUCT, use it
					common_type = element_type;
					continue;
				}
			} else if (common_type.IsNumeric() && element_type.IsNumeric()) {
				// Combine numeric types - promote to the wider type
				// First check if either is DOUBLE
				if (common_type.id() == LogicalTypeId::DOUBLE || element_type.id() == LogicalTypeId::DOUBLE) {
					common_type = LogicalType::DOUBLE;
				}
				// Then check integer types in order of size
				else if (common_type.id() == LogicalTypeId::BIGINT || element_type.id() == LogicalTypeId::BIGINT) {
					common_type = LogicalType::BIGINT;
				} else if (common_type.id() == LogicalTypeId::INTEGER || element_type.id() == LogicalTypeId::INTEGER) {
					common_type = LogicalType::INTEGER;
				} else if (common_type.id() == LogicalTypeId::SMALLINT ||
				           element_type.id() == LogicalTypeId::SMALLINT) {
					common_type = LogicalType::SMALLINT;
				}
				// If both are TINYINT, keep TINYINT
			} else {
				common_type = LogicalType::VARCHAR;
				break; // No need to check further once we've fallen back to VARCHAR
			}
		}

		return LogicalType::LIST(common_type);
	}
	case YAML::NodeType::Map: {
		child_list_t<LogicalType> struct_children;
		for (auto it = node.begin(); it != node.end(); ++it) {
			std::string key = it->first.Scalar();
			LogicalType value_type = DetectYAMLTypeImpl(it->second, budget);
			struct_children.push_back(make_pair(CompatMakeIdentifier(key), value_type));
		}
		// Empty maps create STRUCT() with no children, which DuckDB cannot cast
		// Return YAML type for empty maps to preserve them as opaque values (issue #33)
		// Note: MergeStructTypes handles empty structs when merging with non-empty ones
		if (struct_children.empty()) {
			return YAMLTypes::YAMLType();
		}
		return LogicalType::STRUCT(struct_children);
	}
	case YAML::NodeType::Null:
		return LogicalType::SQLNULL;
	default:
		return LogicalType::VARCHAR;
	}
}

LogicalType YAMLReader::ResolveNullTypes(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::SQLNULL:
		return LogicalType::VARCHAR;
	case LogicalTypeId::LIST:
		return LogicalType::LIST(ResolveNullTypes(ListType::GetChildType(type)));
	case LogicalTypeId::STRUCT: {
		child_list_t<LogicalType> children;
		for (auto &child : StructType::GetChildTypes(type)) {
			children.push_back(make_pair(child.first, ResolveNullTypes(child.second)));
		}
		return LogicalType::STRUCT(std::move(children));
	}
	default:
		return type;
	}
}

LogicalType YAMLReader::DetectYAMLTypeWithNulls(const YAML::Node &node) {
	yaml_utils::YAMLTraversalBudget budget;
	return DetectYAMLTypeImpl(node, budget);
}

LogicalType YAMLReader::DetectYAMLType(const YAML::Node &node) {
	return ResolveNullTypes(DetectYAMLTypeWithNulls(node));
}

// Helper function to detect YAML type across multiple documents with jagged schema support
// Uses MergeStructTypes to recursively merge nested struct fields from all documents
LogicalType YAMLReader::DetectJaggedYAMLType(const vector<YAML::Node> &nodes) {
	if (nodes.empty()) {
		return LogicalType::VARCHAR;
	}

	// Use first node as base type
	LogicalType merged_type = DetectYAMLTypeWithNulls(nodes[0]);

	// Merge types from all subsequent documents
	for (size_t i = 1; i < nodes.size(); i++) {
		LogicalType node_type = DetectYAMLTypeWithNulls(nodes[i]);

		if (node_type.id() == LogicalTypeId::SQLNULL) {
			continue;
		}
		if (merged_type.id() == LogicalTypeId::SQLNULL) {
			merged_type = node_type;
			continue;
		}

		// If both are structs, merge them recursively
		if (merged_type.id() == LogicalTypeId::STRUCT && node_type.id() == LogicalTypeId::STRUCT) {
			merged_type = MergeStructTypes(merged_type, node_type);
		} else if ((merged_type.HasAlias() && merged_type.GetAlias() == "yaml" &&
		            node_type.id() == LogicalTypeId::STRUCT) ||
		           (node_type.HasAlias() && node_type.GetAlias() == "yaml" &&
		            merged_type.id() == LogicalTypeId::STRUCT)) {
			// Handle empty maps (yaml type) mixed with structs (issue #33)
			// Empty maps can be converted to empty struct values, so use the struct type
			if (merged_type.id() == LogicalTypeId::STRUCT) {
				// merged_type is already STRUCT, keep it
			} else {
				// node_type is STRUCT, use it
				merged_type = node_type;
			}
		} else if (merged_type.id() != node_type.id()) {
			// Different scalar types across nodes - widen compatible numerics (TINYINT + SMALLINT
			// -> SMALLINT, INT + DOUBLE -> DOUBLE); keep the VARCHAR fallback for genuinely
			// incompatible pairs (issue #42).
			if (merged_type.IsNumeric() && node_type.IsNumeric()) {
				merged_type = YAMLReader::WidenConflictingScalarTypes(merged_type, node_type);
			} else {
				merged_type = LogicalType::VARCHAR;
			}
		}
	}

	return ResolveNullTypes(merged_type);
}

// Helper function to convert YAML node to DuckDB value.
// Budget-carrying worker (see DetectYAMLTypeImpl) — bounds recursion depth and
// total node expansion so alias-bombed / deeply-nested input fails cleanly.
// A value reads as what detection saw: 0x1F is 31. A partial number, such as 12abc, is not a number.
static bool TryParseYAMLInteger(const std::string &scalar_value, int64_t &result) {
	if (yaml_utils::ParseCoreInteger(scalar_value, result)) {
		return true;
	}
	// A whole float, such as 1e3, also fits a column typed as an integer
	const char *number_start = scalar_value.c_str();
	const char *number_end = number_start + scalar_value.size();
	char *parse_end;
	errno = 0;
	const double double_val = std::strtod(number_start, &parse_end);
	if (parse_end == number_start || parse_end != number_end || errno == ERANGE ||
	    double_val != std::floor(double_val)) {
		return false;
	}
	// 2^63 is the first double that does not fit
	if (double_val < -9223372036854775808.0 || double_val >= 9223372036854775808.0) {
		return false;
	}
	result = static_cast<int64_t>(double_val);
	return true;
}

// Whether a plain integer has no exact DOUBLE, such as 2^53 + 1. As a DOUBLE it would read as a different number.
static bool IsIntegerInexactAsDouble(const YAML::Node &node) {
	if (!node || !node.IsScalar() || yaml_utils::IsStringScalar(node) ||
	    yaml_utils::ClassifyPlainScalar(node.Scalar()) != yaml_utils::YAMLCoreKind::INTEGER) {
		return false;
	}
	int64_t value;
	if (!yaml_utils::ParseCoreInteger(node.Scalar(), value)) {
		return true; // Past BIGINT
	}
	const double as_double = static_cast<double>(value);
	// 2^63 is the first double past BIGINT, so it cannot be cast back
	return as_double >= 9223372036854775808.0 || static_cast<int64_t>(as_double) != value;
}

// Input text quoted in an error, cut so that a hostile file cannot make an error message of its own size.
// The cut backs off to the start of a UTF-8 character, so the message stays valid UTF-8. Text that is not valid UTF-8
// is shown as its first 100 bytes. Valid characters stay as they are. Each other byte from 0x80 up is shown as \xNN,
// and a backslash as \\, so that a shown \x80 is never the plain text \x80 of the file.
static string ErrorExcerpt(const string &text) {
	idx_t n = MinValue<idx_t>(text.size(), 100);
	while (n > 0 && n < text.size() && (static_cast<uint8_t>(text[n]) & 0xC0) == 0x80) {
		n--;
	}
	if (text.empty() || (n > 0 && Utf8Proc::IsValid(text.c_str(), n))) {
		return text.substr(0, n);
	}
	static const char HEX[] = "0123456789abcdef";
	const idx_t limit = MinValue<idx_t>(text.size(), 100);
	string escaped;
	idx_t i = 0;
	while (i < limit) {
		const auto byte = static_cast<uint8_t>(text[i]);
		if (byte < 0x80) {
			if (byte == '\\') {
				escaped += '\\';
			}
			escaped += static_cast<char>(byte);
			i++;
			continue;
		}
		// Length of the character that starts here, when it is valid UTF-8
		idx_t len = 0;
		if ((byte & 0xE0) == 0xC0) {
			len = 2;
		} else if ((byte & 0xF0) == 0xE0) {
			len = 3;
		} else if ((byte & 0xF8) == 0xF0) {
			len = 4;
		}
		if (len > 0 && i + len <= text.size() && Utf8Proc::IsValid(text.c_str() + i, len)) {
			if (i + len > limit) {
				break; // A cut never splits a valid character
			}
			escaped.append(text, i, len);
			i += len;
			continue;
		}
		escaped += "\\x";
		escaped += HEX[byte >> 4];
		escaped += HEX[byte & 0xF];
		i++;
	}
	return escaped;
}

// A value that the column type cannot hold. Strict callers raise an error, because NULL here is data lost in silence.
static Value MismatchedValue(const YAML::Node &node, const LogicalType &target_type, bool strict) {
	if (!strict) {
		return Value(target_type);
	}
	std::string description;
	if (node.IsScalar()) {
		description = "\"" + ErrorExcerpt(node.Scalar()) + "\"";
	} else if (node.IsMap()) {
		description = "a map";
	} else {
		description = "a sequence";
	}
	throw InvalidInputException("Cannot read %s as %s. A column type comes from a sample of the rows. Set 'columns', "
	                            "increase 'sample_size' (-1 reads every row), or set 'ignore_errors' to read this "
	                            "value as NULL.",
	                            description, target_type.ToString());
}

static std::string YAMLNodeToFlowText(const YAML::Node &node) {
	YAML::Emitter out;
	yaml_utils::ConfigureEmitter(out, yaml_utils::YAMLFormat::FLOW);
	yaml_utils::EmitNodeWithStringStyle(out, node, yaml_utils::YAMLStringStyle::QUOTED);
	return out.c_str();
}

// A path joins with a control character, so the column "a.b" and the field b of column a stay apart. So do the column
// "a[]" and the elements of the list a.
static string JoinFieldPath(const string &path, const string &field) {
	return path.empty() ? field : path + '\x1f' + field;
}

static string JoinElementPath(const string &path) {
	return path + '\x1e';
}

// A path only when there are formats to look up, so that other reads build no strings
static string ListElementPath(const YAMLColumnFormats *formats, const string &path) {
	return formats ? JoinElementPath(path) : string();
}

static string StructFieldPath(const YAMLColumnFormats *formats, const string &path, const string &field) {
	if (!formats) {
		return string();
	}
	return JoinFieldPath(path, field);
}

static Value YAMLNodeToValueImpl(const YAML::Node &node, const LogicalType &target_type, bool strict,
                                 yaml_utils::YAMLTraversalBudget &budget, const YAMLColumnFormats *formats,
                                 const string &path) {
	if (!node) {
		return Value(target_type); // NULL value
	}
	yaml_utils::YAMLBudgetScope scope(budget);

	// Handle JSON type conversion - applies to all node types
	if ((target_type.HasAlias() && target_type.GetAlias() == "json") || target_type.ToString() == "JSON") {
		// First convert YAML node to YAML string, then use the same path as yaml_to_json function
		YAML::Emitter out;
		yaml_utils::ConfigureEmitter(out, yaml_utils::YAMLFormat::BLOCK);
		yaml_utils::EmitNodeWithStringStyle(out, node, yaml_utils::YAMLStringStyle::QUOTED);
		std::string yaml_str = out.c_str();

		// Now parse and convert to JSON using the same logic as yaml_to_json
		try {
			const auto docs = yaml_utils::ParseYAML(yaml_str, true);
			std::string json_str;
			if (docs.empty()) {
				json_str = "null";
			} else if (docs.size() == 1) {
				json_str = yaml_utils::YAMLNodeToJSON(docs[0]);
			} else {
				json_str = "[";
				for (idx_t doc_idx = 0; doc_idx < docs.size(); doc_idx++) {
					if (doc_idx > 0) {
						json_str += ",";
					}
					json_str += yaml_utils::YAMLNodeToJSON(docs[doc_idx]);
				}
				json_str += "]";
			}
			return Value(json_str);
		} catch (const std::exception &e) {
			return Value(target_type); // Return NULL on error
		}
	}

	// Handle YAML type conversion - applies to all node types
	if (target_type.HasAlias() && target_type.GetAlias() == "yaml") {
		// Emit as YAML string
		YAML::Emitter out;
		yaml_utils::ConfigureEmitter(out, yaml_utils::YAMLFormat::FLOW);
		yaml_utils::EmitNodeWithStringStyle(out, node, yaml_utils::YAMLStringStyle::QUOTED);
		return Value(out.c_str());
	}

	// Handle based on YAML node type
	switch (node.Type()) {
	case YAML::NodeType::Scalar: {
		std::string scalar_value = node.Scalar();

		if (formats && (target_type.id() == LogicalTypeId::DATE || target_type.id() == LogicalTypeId::TIMESTAMP)) {
			const auto format = formats->find(path);
			if (format != formats->end()) {
				string error_message;
				date_t date_result;
				timestamp_t timestamp_result;
				if (target_type.id() == LogicalTypeId::DATE &&
				    format->second.TryParseDate(string_t(scalar_value), date_result, error_message)) {
					return Value::DATE(date_result);
				}
				if (target_type.id() == LogicalTypeId::TIMESTAMP &&
				    format->second.TryParseTimestamp(string_t(scalar_value), timestamp_result, error_message)) {
					return Value::TIMESTAMP(timestamp_result);
				}
				return MismatchedValue(node, target_type, strict);
			}
		}

		if (target_type.id() == LogicalTypeId::VARCHAR) {
			return Value(scalar_value);
		} else if (target_type.id() == LogicalTypeId::UUID) {
			hugeint_t uuid_result;
			if (UUID::FromString(scalar_value, uuid_result)) {
				return Value::UUID(uuid_result);
			}
			return MismatchedValue(node, target_type, strict);
		} else if (target_type.id() == LogicalTypeId::BOOLEAN) {
			// Handle case-insensitive boolean values
			std::string lower_value = scalar_value;
			std::transform(lower_value.begin(), lower_value.end(), lower_value.begin(), ::tolower);

			if (lower_value == "true" || lower_value == "yes" || lower_value == "on" || lower_value == "y" ||
			    lower_value == "t") {
				return Value::BOOLEAN(true);
			} else if (lower_value == "false" || lower_value == "no" || lower_value == "off" || lower_value == "n" ||
			           lower_value == "f") {
				return Value::BOOLEAN(false);
			}
			return MismatchedValue(node, target_type, strict);
		} else if (target_type.id() == LogicalTypeId::TINYINT || target_type.id() == LogicalTypeId::SMALLINT ||
		           target_type.id() == LogicalTypeId::INTEGER || target_type.id() == LogicalTypeId::BIGINT) {
			int64_t val;
			if (!TryParseYAMLInteger(scalar_value, val)) {
				return MismatchedValue(node, target_type, strict);
			}
			if (target_type.id() == LogicalTypeId::TINYINT && val >= -128 && val <= 127) {
				return Value::TINYINT(static_cast<int8_t>(val));
			} else if (target_type.id() == LogicalTypeId::SMALLINT && val >= -32768 && val <= 32767) {
				return Value::SMALLINT(static_cast<int16_t>(val));
			} else if (target_type.id() == LogicalTypeId::INTEGER && val >= -2147483648LL && val <= 2147483647LL) {
				return Value::INTEGER(static_cast<int32_t>(val));
			} else if (target_type.id() == LogicalTypeId::BIGINT) {
				return Value::BIGINT(val);
			}
			return MismatchedValue(node, target_type, strict);
		} else if (target_type.id() == LogicalTypeId::DOUBLE) {
			if (IsIntegerInexactAsDouble(node)) {
				return MismatchedValue(node, target_type, strict);
			}
			double core_value;
			if (yaml_utils::ParseCoreFloat(scalar_value, core_value)) {
				return Value::DOUBLE(core_value);
			}

			// A column typed as DOUBLE also accepts other spellings
			std::string lower_val = scalar_value;
			std::transform(lower_val.begin(), lower_val.end(), lower_val.begin(), ::tolower);

			if (lower_val == "inf" || lower_val == "infinity") {
				return Value::DOUBLE(std::numeric_limits<double>::infinity());
			} else if (lower_val == "-inf" || lower_val == "-infinity") {
				return Value::DOUBLE(-std::numeric_limits<double>::infinity());
			} else if (lower_val == "nan") {
				return Value::DOUBLE(std::numeric_limits<double>::quiet_NaN());
			}

			const char *number_start = scalar_value.c_str();
			char *parse_end;
			errno = 0;
			const double val = std::strtod(number_start, &parse_end);
			if (parse_end == number_start || parse_end != number_start + scalar_value.size() || errno == ERANGE) {
				return MismatchedValue(node, target_type, strict);
			}
			return Value::DOUBLE(val);
		} else if (target_type.id() == LogicalTypeId::DATE) {
			idx_t pos = 0;
			date_t date_result;
			bool special = false;
			auto date_cast_result =
			    Date::TryConvertDate(scalar_value.c_str(), scalar_value.length(), pos, date_result, special, false);
			if (date_cast_result == DateCastResult::SUCCESS && pos == scalar_value.length()) {
				return Value::DATE(date_result);
			}
			return MismatchedValue(node, target_type, strict);
		} else if (target_type.id() == LogicalTypeId::TIMESTAMP) {
			timestamp_t timestamp_result;
			// With an offset, the instant in UTC, as a cast to TIMESTAMP gives. A zone other than UTC is a mismatch.
			if (Timestamp::TryConvertTimestamp(scalar_value.c_str(), scalar_value.length(), timestamp_result, true) ==
			    TimestampCastResult::SUCCESS) {
				return Value::TIMESTAMP(timestamp_result);
			}
			return MismatchedValue(node, target_type, strict);
		} else if (target_type.id() == LogicalTypeId::TIMESTAMP_TZ) {
			timestamp_t timestamp_result;
			if (Timestamp::TryConvertTimestamp(scalar_value.c_str(), scalar_value.length(), timestamp_result, true) ==
			    TimestampCastResult::SUCCESS) {
				return Value::TIMESTAMPTZ(timestamp_tz_t(timestamp_result));
			}
			return MismatchedValue(node, target_type, strict);
		} else if (target_type.id() == LogicalTypeId::TIME) {
			idx_t pos = 0;
			dtime_t time_result;
			if (Time::TryConvertTime(scalar_value.c_str(), scalar_value.length(), pos, time_result, false) &&
			    pos == scalar_value.length()) {
				return Value::TIME(time_result);
			}
			return MismatchedValue(node, target_type, strict);
		}
		// If target type is STRUCT or LIST but we have a scalar, return NULL
		// This handles type mismatches where schema detection saw a different type
		if (target_type.id() == LogicalTypeId::STRUCT || target_type.id() == LogicalTypeId::LIST ||
		    target_type.id() == LogicalTypeId::MAP) {
			return MismatchedValue(node, target_type, strict);
		}
		return Value(scalar_value); // Default to string
	}
	case YAML::NodeType::Sequence: {
		if (target_type.id() == LogicalTypeId::VARCHAR) {
			return Value(YAMLNodeToFlowText(node));
		}
		if (target_type.id() != LogicalTypeId::LIST) {
			return MismatchedValue(node, target_type, strict);
		}
		// Get child type for list (used by both the empty-list and non-empty branches).
		auto child_type = ListType::GetChildType(target_type);
		if (node.size() == 0) {
			// Empty lists need an explicit element type — pass the CHILD type, not
			// `target_type` (which is the whole LIST<child>). Previously this passed
			// `target_type`, producing a Value with type LIST<LIST<child>> that
			// poisoned outer struct unification (issue #37) when the first row of a
			// struct-array field had an empty list and a later row had data:
			//
			//   data_models: []                  -> LIST<LIST<VARCHAR>>  (bug)
			//   data_models: [OVR-DM-001]        -> LIST<VARCHAR>        (correct)
			//
			// Unification then tried to cast the second row's VARCHAR element to
			// LIST<VARCHAR> and failed with the misleading "Failed to cast value:
			// Type VARCHAR ... can't be cast to the destination type VARCHAR[]"
			// error from the bug report. The fix is to use child_type uniformly.
			return Value::LIST(child_type, {});
		}

		// Create list of values - recursively convert each element
		vector<Value> values;
		for (size_t idx = 0; idx < node.size(); idx++) {
			values.push_back(
			    YAMLNodeToValueImpl(node[idx], child_type, strict, budget, formats, ListElementPath(formats, path)));
		}

		return Value::LIST(values);
	}
	case YAML::NodeType::Map: {
		if (target_type.id() == LogicalTypeId::VARCHAR) {
			return Value(YAMLNodeToFlowText(node));
		}
		if (target_type.id() == LogicalTypeId::MAP) {
			// Each key and value reads as a STRUCT field of the same type does, in the order of the document
			const auto &key_type = MapType::KeyType(target_type);
			const auto &value_type = MapType::ValueType(target_type);
			vector<Value> keys;
			vector<Value> values;
			// The set Value::MAP checks its keys with, so keys with different text that DuckDB counts as equal (0.0 and
			// -0.0 under DOUBLE) are found here too, and the error can name them.
			value_set_t seen_keys;
			for (auto it = node.begin(); it != node.end(); ++it) {
				auto key = YAMLNodeToValueImpl(it->first, key_type, strict, budget, nullptr, string());
				// A FLOAT or DECIMAL key reads as its text. Cast it, so that keys DuckDB counts as equal (0.0 and -0.0,
				// 1.0 and 1.00) are found below and named. A key that does not cast stays as it is, and Value::MAP
				// raises its own error.
				if (!key.IsNull() && key.type() != key_type) {
					auto cast_key = key.DefaultTryCastAs(key_type);
					if (cast_key) {
						key = std::move(*cast_key);
					}
				}
				// A MAP cannot hold a NULL key or a repeated key. The map does not fit, and Value::MAP would throw past
				// ignore_errors and lose the rest of the file.
				string cause;
				if (key.IsNull()) {
					cause = "a null key";
				} else {
					auto seen = seen_keys.insert(key);
					if (!seen.second) {
						const auto first = ErrorExcerpt(seen.first->ToString());
						const auto again = ErrorExcerpt(key.ToString());
						cause = first == again ? "the key \"" + again + "\" twice"
						                       : "the keys \"" + first + "\" and \"" + again +
						                             "\", which are equal as " + key_type.ToString() + ",";
					}
				}
				if (!cause.empty()) {
					if (!strict) {
						return Value(target_type);
					}
					throw InvalidInputException("Cannot read a map with %s as %s. Set 'ignore_errors' to read this map "
					                            "as NULL.",
					                            cause, target_type.ToString());
				}
				keys.push_back(std::move(key));
				values.push_back(YAMLNodeToValueImpl(it->second, value_type, strict, budget, nullptr, string()));
			}
			// The checks above are Value::MAP's own, so it should not throw. Its key checks raise
			// InvalidInputException, a mismatch of this value only; any other exception, such as std::bad_alloc, is not
			// a mismatch.
			try {
				return Value::MAP(key_type, value_type, std::move(keys), std::move(values));
			} catch (const InvalidInputException &e) {
				if (!strict) {
					return Value(target_type);
				}
				throw InvalidInputException("Cannot read a map as %s: %s Set 'ignore_errors' to read this map as NULL.",
				                            target_type.ToString(), ErrorExcerpt(ErrorData(e).RawMessage()));
			}
		}
		if (target_type.id() != LogicalTypeId::STRUCT) {
			return MismatchedValue(node, target_type, strict);
		}

		// Get struct children
		auto &struct_children = StructType::GetChildTypes(target_type);

		// Create struct values
		child_list_t<Value> struct_values;
		for (auto &entry : struct_children) {
			auto entry_name = CompatIdentifierName(entry.first);
			const YAML::Node field_value = node[entry_name];
			if (field_value) {
				struct_values.push_back(
				    make_pair(entry.first, YAMLNodeToValueImpl(field_value, entry.second, strict, budget, formats,
				                                               StructFieldPath(formats, path, entry_name))));
			} else {
				struct_values.push_back(make_pair(entry.first, Value(entry.second))); // NULL value
			}
		}

		return Value::STRUCT(struct_values);
	}
	default:
		return Value(target_type); // NULL for unknown type
	}
}

Value YAMLReader::YAMLNodeToValue(const YAML::Node &node, const LogicalType &target_type, bool strict,
                                  const YAMLColumnFormats *formats, const string &path) {
	yaml_utils::YAMLTraversalBudget budget;
	return YAMLNodeToValueImpl(node, target_type, strict, budget, formats && !formats->empty() ? formats : nullptr,
	                           path);
}

// read_json's formats that DuckDB cannot cast directly, most preferred first. It tries its list from back to front.
static const char *const DATE_FORMAT_CANDIDATES[] = {"%y-%m-%d", "%d-%m-%y", "%d-%m-%Y", "%m-%d-%y", "%m-%d-%Y"};
static const char *const TIMESTAMP_FORMAT_CANDIDATES[] = {"%y-%m-%d %H:%M:%S", "%d-%m-%y %H:%M:%S", "%d-%m-%Y %H:%M:%S",
                                                          "%m-%d-%y %I:%M:%S %p", "%m-%d-%Y %I:%M:%S %p"};

template <class FITS>
static bool FitsEveryValue(const vector<string> &values, const FITS &fits) {
	return std::all_of(values.begin(), values.end(), fits);
}

void YAMLReader::KeepSampledIntegersExact(LogicalType &type, const vector<YAML::Node> &nodes) {
	if (type.id() == LogicalTypeId::LIST) {
		vector<YAML::Node> elements;
		for (const YAML::Node &node : nodes) {
			if (node && node.IsSequence()) {
				for (size_t idx = 0; idx < node.size(); idx++) {
					elements.push_back(node[idx]);
				}
			}
		}
		auto child_type = ListType::GetChildType(type);
		KeepSampledIntegersExact(child_type, elements);
		type = LogicalType::LIST(child_type);
	} else if (type.id() == LogicalTypeId::STRUCT) {
		child_list_t<LogicalType> children;
		for (auto &entry : StructType::GetChildTypes(type)) {
			const auto field = CompatIdentifierName(entry.first);
			vector<YAML::Node> values;
			for (const YAML::Node &node : nodes) {
				if (node && node.IsMap()) {
					const YAML::Node value = node[field];
					if (value) {
						values.push_back(value);
					}
				}
			}
			auto child_type = entry.second;
			KeepSampledIntegersExact(child_type, values);
			children.push_back(make_pair(entry.first, child_type));
		}
		type = LogicalType::STRUCT(std::move(children));
	} else if (type.id() == LogicalTypeId::DOUBLE &&
	           std::any_of(nodes.begin(), nodes.end(), IsIntegerInexactAsDouble)) {
		// As read_xml does, an integer beside a float keeps the type DOUBLE only if the integer stays exact
		type = LogicalType::VARCHAR;
	}
}

void YAMLReader::DetectColumnFormats(LogicalType &type, const vector<YAML::Node> &nodes, const string &path,
                                     YAMLColumnFormats &formats) {
	if (type.id() == LogicalTypeId::LIST) {
		vector<YAML::Node> elements;
		for (const YAML::Node &node : nodes) {
			if (node && node.IsSequence()) {
				for (size_t idx = 0; idx < node.size(); idx++) {
					elements.push_back(node[idx]);
				}
			}
		}
		auto child_type = ListType::GetChildType(type);
		DetectColumnFormats(child_type, elements, JoinElementPath(path), formats);
		type = LogicalType::LIST(child_type);
		return;
	}
	if (type.id() == LogicalTypeId::STRUCT) {
		child_list_t<LogicalType> children;
		for (auto &entry : StructType::GetChildTypes(type)) {
			const auto field = CompatIdentifierName(entry.first);
			vector<YAML::Node> values;
			for (const YAML::Node &node : nodes) {
				if (node && node.IsMap()) {
					const YAML::Node value = node[field];
					if (value) {
						values.push_back(value);
					}
				}
			}
			auto child_type = entry.second;
			DetectColumnFormats(child_type, values, JoinFieldPath(path, field), formats);
			children.push_back(make_pair(entry.first, child_type));
		}
		type = LogicalType::STRUCT(std::move(children));
		return;
	}
	if (type.id() == LogicalTypeId::DOUBLE) {
		KeepSampledIntegersExact(type, nodes);
		return;
	}
	if (type.id() != LogicalTypeId::VARCHAR || type.HasAlias()) {
		return;
	}

	vector<string> values;
	for (const auto &node : nodes) {
		if (!node || node.IsNull()) {
			continue;
		}
		if (!node.IsScalar() || node.Scalar().empty() || !StringUtil::CharacterIsDigit(node.Scalar()[0])) {
			return;
		}
		values.push_back(node.Scalar());
	}
	if (values.empty()) {
		return;
	}

	string error_message;
	for (const auto candidate : DATE_FORMAT_CANDIDATES) {
		StrpTimeFormat format;
		StrTimeFormat::ParseFormatSpecifier(candidate, format);
		date_t date_result;
		if (FitsEveryValue(values, [&](const string &value) {
			    return format.TryParseDate(string_t(value), date_result, error_message);
		    })) {
			formats.emplace(path, std::move(format));
			type = LogicalType::DATE;
			return;
		}
	}
	for (const auto candidate : TIMESTAMP_FORMAT_CANDIDATES) {
		StrpTimeFormat format;
		StrTimeFormat::ParseFormatSpecifier(candidate, format);
		timestamp_t timestamp_result;
		if (FitsEveryValue(values, [&](const string &value) {
			    return format.TryParseTimestamp(string_t(value), timestamp_result, error_message);
		    })) {
			formats.emplace(path, std::move(format));
			type = LogicalType::TIMESTAMP;
			return;
		}
	}
}

} // namespace duckdb
