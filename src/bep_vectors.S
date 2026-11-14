    .section .vectors,"ax"
    .globl bep_vectors
bep_vectors:
    bra.w bep_parser_init
    bra.w bep_parser_feed
    bra.w bep_encode_hello
    bra.w bep_encode_cluster_folders
    bra.w bep_encode_empty_index
    bra.w bep_encode_installed
    bra.w bep_encode_index_block
    bra.w bep_encode_request
    bra.w bep_encode_response_header
    bra.w bep_encode_error
    bra.w bep_encode_ping
    bra.w bep_encode_close
    bra.w bep_version_compare
    bra.w bep_version_advance
