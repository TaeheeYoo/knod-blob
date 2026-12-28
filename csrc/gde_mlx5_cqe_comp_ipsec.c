// SPDX-License-Identifier: GPL-2.0-or-later
/* KNOD_PERSIST_FMT_MLX5_CQE_COMP's crypto pool: its queues' IPsec jobs. */
#include "gde.h"
#define MLX5_CQE_COMP	1
#include "nic_mlx5.h"

#define GDE_IPSEC
#define GDE_FN(f)	cfn_##f##_mlx5_cqe_comp_ipsec
#include "gde_engine.h"
