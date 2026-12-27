//# Pruning unused errors changes enum values between generated headers.
enum SchemacErr {
    SCHEMAC_ERR_SYNTAX = 1,
//#opt SCHEMAC_ERR_DEPTH
    SCHEMAC_ERR_DEPTH,
//#end
//#opt SCHEMAC_ERR_UTF8
    SCHEMAC_ERR_UTF8,
//#end
//#opt SCHEMAC_ERR_TYPE
    SCHEMAC_ERR_TYPE,
//#end
//#opt SCHEMAC_ERR_MISSING
    SCHEMAC_ERR_MISSING, // missing required member
//#end
//#opt SCHEMAC_ERR_UNKNOWN
    SCHEMAC_ERR_UNKNOWN, // undeclared member in a closed object
//#end
//#opt SCHEMAC_ERR_ENUM
    SCHEMAC_ERR_ENUM,
//#end
//#opt SCHEMAC_ERR_PATTERN
    SCHEMAC_ERR_PATTERN, // pattern mismatch
//#end
//#opt SCHEMAC_ERR_RANGE
    SCHEMAC_ERR_RANGE,
//#end
//#opt SCHEMAC_ERR_AMBIGUOUS
    SCHEMAC_ERR_AMBIGUOUS, // cannot select a union branch
//#end
//#opt SCHEMAC_ERR_SPACE
    SCHEMAC_ERR_SPACE, // arena exhausted
//#end
//#opt SCHEMAC_ERR_DUPLICATE
    SCHEMAC_ERR_DUPLICATE, // duplicate member or uniqueItems violation
//#end
//#opt SCHEMAC_ERR_SCHEMA
    SCHEMAC_ERR_SCHEMA, // subschema validation failed
//#end
};
