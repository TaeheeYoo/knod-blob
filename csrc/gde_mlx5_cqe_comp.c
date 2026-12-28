// SPDX-License-Identifier: GPL-2.0-or-later
/* The GDE engine on ConnectX-6 Dx on, its RX CQ compressed:
 * KNOD_PERSIST_FMT_MLX5_CQE_COMP.
 */
#include "gde.h"
#define MLX5_CQE_COMP	1
#include "nic_mlx5.h"

#define GDE_FN(f)	cfn_##f##_mlx5_cqe_comp
#include "gde_engine.h"
