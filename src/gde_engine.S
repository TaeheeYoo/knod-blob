// SPDX-License-Identifier: GPL-2.0-or-later
//
// The GDE engines, one per NIC format: knod_gde_engine_f<KNOD_PERSIST_FMT_*>.

#include "gde_engine.inc"

#define MLX5_CX5	GDE_CAT(knod_gde_engine_f, KNOD_PERSIST_FMT_MLX5_CX5)
#define BNXT_P5		GDE_CAT(knod_gde_engine_f, KNOD_PERSIST_FMT_BNXT_P5)
#define BNXT_P7		GDE_CAT(knod_gde_engine_f, KNOD_PERSIST_FMT_BNXT_P7)
#define MLX5_CQE_COMP	GDE_CAT(knod_gde_engine_f, KNOD_PERSIST_FMT_MLX5_CQE_COMP)
#define SFC_EF10	GDE_CAT(knod_gde_engine_f, KNOD_PERSIST_FMT_SFC_EF10)
#define HOST		GDE_CAT(knod_gde_engine_f, KNOD_PERSIST_FMT_HOST)

	GDE_ENGINE MLX5_CX5, mlx5_cx5, 0
	CFN_BODY_gde_init_mlx5_cx5
	CFN_BODY_gde_round_begin_mlx5_cx5
	CFN_BODY_gde_claimed_mlx5_cx5
	CFN_BODY_gde_round_end_mlx5_cx5
	CFN_BODY_gde_host_seal_mlx5_cx5
	CFN_BODY_gde_host_tx_mlx5_cx5
	GDE_ENGINE_END MLX5_CX5

	GDE_ENGINE BNXT_P5, bnxt_p5, 0
	CFN_BODY_gde_init_bnxt_p5
	CFN_BODY_gde_round_begin_bnxt_p5
	CFN_BODY_gde_claimed_bnxt_p5
	CFN_BODY_gde_round_end_bnxt_p5
	CFN_BODY_gde_host_seal_bnxt_p5
	CFN_BODY_gde_host_tx_bnxt_p5
	GDE_ENGINE_END BNXT_P5

	GDE_ENGINE BNXT_P7, bnxt_p7, 0
	CFN_BODY_gde_init_bnxt_p7
	CFN_BODY_gde_round_begin_bnxt_p7
	CFN_BODY_gde_claimed_bnxt_p7
	CFN_BODY_gde_round_end_bnxt_p7
	CFN_BODY_gde_host_seal_bnxt_p7
	CFN_BODY_gde_host_tx_bnxt_p7
	GDE_ENGINE_END BNXT_P7

	GDE_ENGINE MLX5_CQE_COMP, mlx5_cqe_comp, 0
	CFN_BODY_gde_init_mlx5_cqe_comp
	CFN_BODY_gde_round_begin_mlx5_cqe_comp
	CFN_BODY_gde_claimed_mlx5_cqe_comp
	CFN_BODY_gde_round_end_mlx5_cqe_comp
	CFN_BODY_gde_host_seal_mlx5_cqe_comp
	CFN_BODY_gde_host_tx_mlx5_cqe_comp
	GDE_ENGINE_END MLX5_CQE_COMP

	GDE_ENGINE SFC_EF10, sfc_ef10, 0
	CFN_BODY_gde_init_sfc_ef10
	CFN_BODY_gde_round_begin_sfc_ef10
	CFN_BODY_gde_claimed_sfc_ef10
	CFN_BODY_gde_round_end_sfc_ef10
	CFN_BODY_gde_host_seal_sfc_ef10
	CFN_BODY_gde_host_tx_sfc_ef10
	GDE_ENGINE_END SFC_EF10

	GDE_ENGINE HOST, host, 0
	CFN_BODY_gde_init_host
	CFN_BODY_gde_round_begin_host
	CFN_BODY_gde_claimed_host
	CFN_BODY_gde_round_end_host
	CFN_BODY_gde_host_seal_host
	CFN_BODY_gde_host_tx_host
	GDE_ENGINE_END HOST
