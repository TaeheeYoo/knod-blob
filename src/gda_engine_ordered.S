// SPDX-License-Identifier: GPL-2.0-or-later
//
// The GDA engines for a program whose packets have to see each other's map
// writes, one per NIC format: knod_gda_engine_ordered_f<KNOD_PERSIST_FMT_*>.

#include "gda_engine.inc"

#define MLX5_CX5	GDA_CAT(knod_gda_engine_ordered_f, KNOD_PERSIST_FMT_MLX5_CX5)
#define BNXT_P5		GDA_CAT(knod_gda_engine_ordered_f, KNOD_PERSIST_FMT_BNXT_P5)
#define BNXT_P7		GDA_CAT(knod_gda_engine_ordered_f, KNOD_PERSIST_FMT_BNXT_P7)
#define MLX5_CQE_COMP	GDA_CAT(knod_gda_engine_ordered_f, KNOD_PERSIST_FMT_MLX5_CQE_COMP)
#define HOST		GDA_CAT(knod_gda_engine_ordered_f, KNOD_PERSIST_FMT_HOST)

	GDA_ENGINE MLX5_CX5, mlx5_cx5, 1
	CFN_BODY_gda_init_mlx5_cx5
	CFN_BODY_gda_round_begin_ordered_mlx5_cx5
	CFN_BODY_gda_parked_mlx5_cx5
	CFN_BODY_gda_claimed_mlx5_cx5
	CFN_BODY_gda_round_end_mlx5_cx5
	CFN_BODY_gda_host_seal_mlx5_cx5
	CFN_BODY_gda_host_tx_mlx5_cx5
	GDA_ENGINE_END MLX5_CX5

	GDA_ENGINE BNXT_P5, bnxt_p5, 1
	CFN_BODY_gda_init_bnxt_p5
	CFN_BODY_gda_round_begin_ordered_bnxt_p5
	CFN_BODY_gda_parked_bnxt_p5
	CFN_BODY_gda_claimed_bnxt_p5
	CFN_BODY_gda_round_end_bnxt_p5
	CFN_BODY_gda_host_seal_bnxt_p5
	CFN_BODY_gda_host_tx_bnxt_p5
	GDA_ENGINE_END BNXT_P5

	GDA_ENGINE BNXT_P7, bnxt_p7, 1
	CFN_BODY_gda_init_bnxt_p7
	CFN_BODY_gda_round_begin_ordered_bnxt_p7
	CFN_BODY_gda_parked_bnxt_p7
	CFN_BODY_gda_claimed_bnxt_p7
	CFN_BODY_gda_round_end_bnxt_p7
	CFN_BODY_gda_host_seal_bnxt_p7
	CFN_BODY_gda_host_tx_bnxt_p7
	GDA_ENGINE_END BNXT_P7

	GDA_ENGINE MLX5_CQE_COMP, mlx5_cqe_comp, 1
	CFN_BODY_gda_init_mlx5_cqe_comp
	CFN_BODY_gda_round_begin_ordered_mlx5_cqe_comp
	CFN_BODY_gda_parked_mlx5_cqe_comp
	CFN_BODY_gda_claimed_mlx5_cqe_comp
	CFN_BODY_gda_round_end_mlx5_cqe_comp
	CFN_BODY_gda_host_seal_mlx5_cqe_comp
	CFN_BODY_gda_host_tx_mlx5_cqe_comp
	GDA_ENGINE_END MLX5_CQE_COMP

	GDA_ENGINE HOST, host, 1
	CFN_BODY_gda_init_host
	CFN_BODY_gda_round_begin_ordered_host
	CFN_BODY_gda_parked_host
	CFN_BODY_gda_claimed_host
	CFN_BODY_gda_round_end_host
	CFN_BODY_gda_host_seal_host
	CFN_BODY_gda_host_tx_host
	GDA_ENGINE_END HOST
