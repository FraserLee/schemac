//# Emitted above the prototypes, outside their extern "C" block.
enum SchemacErr {
    SCHEMAC_ERR_SYNTAX = 1,
    SCHEMAC_ERR_DEPTH,
    SCHEMAC_ERR_UTF8,
    SCHEMAC_ERR_TYPE,
    SCHEMAC_ERR_MISSING, // a required member was absent
    SCHEMAC_ERR_UNKNOWN, // an unknown member, where the schema closed the object
    SCHEMAC_ERR_ENUM,
    SCHEMAC_ERR_RANGE,
    SCHEMAC_ERR_AMBIGUOUS, // a union whose branch could not be determined
    SCHEMAC_ERR_SPACE, // the arena ran out
    SCHEMAC_ERR_DUPLICATE, // a declared member given twice, decoding or encoding
};
