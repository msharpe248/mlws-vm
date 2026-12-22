/* qlist.inc - every quickened form with a handler in qforms.inc, as QL(form):
 * the entries of the dispatch table, for whichever QL the includer defines. */
        QL(Q_MOV_II) QL(Q_MOV_IK) QL(Q_MOV_FF) QL(Q_MOV_FK) QL(Q_MOV_RR) QL(Q_MOV_PP)
#define X(N, o) QL(Q_##N##_III) QL(Q_##N##_IIK) QL(Q_##N##_II) QL(Q_##N##_IK)
        QARITH_OPS(X)
#undef X
#define X(N, o) QL(Q_F##N##_FFF) QL(Q_F##N##_FFK) QL(Q_F##N##_FF) QL(Q_F##N##_FK) QL(Q_F##N##_FKF)
        QFARITH_OPS(X)
#undef X
#define X(N, o) QL(Q_##N##_II) QL(Q_##N##_IK)
        QBRANCH_OPS(X)
#undef X
        QL(Q_REM_IIK) QL(Q_REM_IK) QL(Q_DIV_IIK) QL(Q_DIV_IK)
        QL(Q_INC_I) QL(Q_DEC_I) QL(Q_BZ_I) QL(Q_BNZ_I) QL(Q_JMP) QL(Q_CALL_R) QL(Q_RET_R)
        QL(Q_BZ_R) QL(Q_BNZ_R) QL(Q_CALLI_R)
        QL(Q_LDF_I) QL(Q_LDF_F) QL(Q_LDF_R) QL(Q_STF_I) QL(Q_STF_F) QL(Q_STF_R)
        QL(Q_LDE_I) QL(Q_LDE_F) QL(Q_LDE_R) QL(Q_STE_I) QL(Q_STE_F) QL(Q_STE_R)
        QL(Q_CALL_RK) QL(Q_CALLI_RK) QL(Q_RET_RK) QL(Q_MOV_RK)
        QL(Q_LDG_I) QL(Q_LDG_F) QL(Q_LDG_R) QL(Q_STG_I) QL(Q_STG_F) QL(Q_STG_R)
        QL(Q_LDEK_I) QL(Q_LDEK_F) QL(Q_LDEK_R) QL(Q_STEK_I) QL(Q_STEK_F) QL(Q_STEK_R)
        QL(Q_LDU_I) QL(Q_LDU_F) QL(Q_LDU_R) QL(Q_STU_I) QL(Q_STU_F) QL(Q_STU_R)
        QL(Q_LEN) QL(Q_TAGOF_E) QL(Q_LPUSH_R) QL(Q_TCALLI_R) QL(Q_LDV_E) QL(Q_LDV_EK)
        QL(Q_NEW) QL(Q_LNEW) QL(Q_STFK) QL(Q_STEC) QL(Q_STECK) QL(Q_STGK) QL(Q_STRCAT_RK) QL(Q_BUFCAT_RK) QL(Q_TOSTR_I) QL(Q_TOSTR_F) QL(Q_SUBSTR_RII)
        QL(Q_BUFNEW_K) QL(Q_BUFPUSH_I) QL(Q_MGETV_I) QL(Q_MGETV_F) QL(Q_MGETV_R) QL(Q_JTAB) QL(Q_CVT_FI)
#define X(N, o) QL(Q_##N##_UU) QL(Q_##N##_UK)
        QUBRANCH_OPS(X)
#undef X
#define X(N, e) QL(Q_##N##_III) QL(Q_##N##_IIK) QL(Q_##N##_II) QL(Q_##N##_IK)
        QSHIFT_OPS(X)
#undef X
#define X(N, f) QL(Q_##N##_F) QL(Q_##N##_FF)
        QFUNARY_OPS(X)
#undef X
        QL(Q_BEQ_RR) QL(Q_BNE_RR) QL(Q_BEQ_RK) QL(Q_BNE_RK) QL(Q_BEQ_RG) QL(Q_BNE_RG)
#define X(N, o) QL(Q_##N##_FF) QL(Q_##N##_FK)
        QSET_OPS(X)
#undef X
#define X(N, o) QL(Q_##N##_FFL) QL(Q_##N##_FKL)
        QBRANCH_OPS(X)
#undef X
        QL(Q_SEQ_RR) QL(Q_SNE_RR) QL(Q_SEQ_RK) QL(Q_SNE_RK) QL(Q_ISA) QL(Q_MGET_R)
        QL(Q_LDED_I) QL(Q_LDED_F) QL(Q_LDED_R) QL(Q_STED_I) QL(Q_STED_F) QL(Q_STED_R) QL(Q_LDV_ED)
        QL(Q_BISA) QL(Q_BNISA) QL(Q_LPUSH_RK)
        QL(Q_BITCAST_FI) QL(Q_BITCAST_IF) QL(Q_TYPEOF) QL(Q_BEQ_EKK) QL(Q_BNE_EKK) QL(Q_TCALL_R)
        QL(Q_MNEW) QL(Q_MSET) QL(Q_MHAS)
        QL(Q_LDMB_U8) QL(Q_STMB_U8) QL(Q_STMBK_U8) QL(Q_BZ_MB_U8) QL(Q_BNZ_MB_U8)
#define X(N, o) QL(Q_##N##_III) QL(Q_##N##_IIK) QL(Q_##N##_II) QL(Q_##N##_IK)
        QMINMAX_OPS(X)
#undef X
#define X(N, o) QL(Q_##N##_III) QL(Q_##N##_II)
        QDIVREM_OPS(X)
#undef X
#define X(N, e) QL(Q_I##N##_I) QL(Q_I##N##_II)
        QIUNARY_OPS(X)
#undef X
#define X(N, o) QL(Q_##N##_III) QL(Q_##N##_IIK)
        QSET_OPS(X)
#undef X
#define X(N, o) QL(Q_W##N##_III) QL(Q_W##N##_IIK) QL(Q_W##N##_II) QL(Q_W##N##_IK)
        QARITH_OPS(X)
#undef X
#define X(N, o) QL(Q_##N##_WW) QL(Q_##N##_WK)
        QBRANCH_OPS(X)
#undef X
        QL(Q_CVT_IF) QL(Q_FMA_FFFF)
#define X(B, bank, w) QL(Q_SEL_##B##_RR) QL(Q_SEL_##B##_RK) QL(Q_SEL_##B##_KR) QL(Q_SEL_##B##_KK)
        QSEL_OPS(X)
#undef X
        QL(Q_STRCMP) QL(Q_LPOP_I) QL(Q_LPOP_F) QL(Q_LPOP_R)
#define X(T, bank, e) QL(Q_LDM_##T) QL(Q_LDMX_##T)
        QLOAD_OPS(X)
#undef X
#define X(T, w, e) QL(Q_STM_##T) QL(Q_STMX_##T)
        QSTORE_OPS(X)
#undef X
#define X(W) QL(Q_STMK_##W) QL(Q_STMXK_##W)
        QSTOREK_OPS(X)
#undef X
