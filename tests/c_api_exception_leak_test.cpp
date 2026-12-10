// Build this as a separate AddressSanitizer/LeakSanitizer executable to check
// that partial results are released on throw or a failed strdup.
// A separate executable avoids unrelated allocations in the full test suite.
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "common/c-api/util.h"

using namespace std;
using namespace swss;

extern "C" char *__real_strdup(const char *);
extern "C" char *__wrap_strdup(const char *s) {
    if (strcmp(s, "fault_field") == 0)
        return nullptr;
    return __real_strdup(s);
}

struct ThrowingFieldName {
    const char *name;
    bool throw_on_access;

    const char *c_str() const {
        if (throw_on_access)
            throw runtime_error("injected field-name conversion failure");
        return name;
    }
};

struct ThrowingFieldValue {
    ThrowingFieldName first;
    string second;
};

int main() {
    bool field_threw = false;
    vector<ThrowingFieldValue> fields = {
        {{"field1", false}, "value1"},
        {{"field2", true}, "value2"},
    };
    try {
        (void)makeFieldValueArray(std::move(fields));
    } catch (const runtime_error &) {
        field_threw = true;
    }

    bool operation_threw = false;
    vector<KeyOpFieldsValuesTuple> entries = {
        {"key1", SET_COMMAND, {{"field1", "value1"}}},
        {"key2", "INVALID_OPERATION", {}},
    };
    try {
        (void)makeKeyOpFieldValuesArray(std::move(entries));
    } catch (const runtime_error &) {
        operation_threw = true;
    }

    bool duplication_threw = false;
    vector<pair<string, string>> names = {
        {"first_field", "value1"},
        {"fault_field", "value2"},
    };
    try {
        auto result = makeFieldValueArray(std::move(names));
        for (size_t i = 0; i < result.len; ++i) {
            free(const_cast<char *>(result.data[i].field));
            SWSSString_free(result.data[i].value);
        }
        SWSSFieldValueArray_free(result);
    } catch (const bad_alloc &) {
        duplication_threw = true;
    }

    bool string_array_threw = false;
    vector<string> strings = {"first_string", "fault_field"};
    try {
        auto result = makeStringArray(std::move(strings));
        SWSSStringArray_free(result);
    } catch (const bad_alloc &) {
        string_array_threw = true;
    }
    return field_threw && operation_threw && duplication_threw && string_array_threw ? 0 : 1;
}
