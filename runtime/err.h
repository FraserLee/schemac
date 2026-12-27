//# Emitted above the prototypes, outside their extern "C" block.
//# Each value is emitted only if something kept can raise it; every decoder
//# can raise SYNTAX. Values stay dense, so they differ between headers.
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
    SCHEMAC_ERR_MISSING, // a required member was absent
//#end
//#opt SCHEMAC_ERR_UNKNOWN
    SCHEMAC_ERR_UNKNOWN, // an unknown member, where the schema closed the object
//#end
//#opt SCHEMAC_ERR_ENUM
    SCHEMAC_ERR_ENUM,
//#end
//#opt SCHEMAC_ERR_PATTERN
    SCHEMAC_ERR_PATTERN, // a string that its schema's pattern does not match
//#end
//#opt SCHEMAC_ERR_RANGE
    SCHEMAC_ERR_RANGE,
//#end
//#opt SCHEMAC_ERR_AMBIGUOUS
    SCHEMAC_ERR_AMBIGUOUS, // a union whose branch could not be determined
//#end
//#opt SCHEMAC_ERR_SPACE
    SCHEMAC_ERR_SPACE, // the arena ran out
//#end
//#opt SCHEMAC_ERR_DUPLICATE
    SCHEMAC_ERR_DUPLICATE, // a member or a uniqueItems element given twice
//#end
//#opt SCHEMAC_ERR_SCHEMA
    SCHEMAC_ERR_SCHEMA, // a value failing a subschema held against it whole
//#end
};
