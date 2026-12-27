// SPDX-License-Identifier: GPL-2.0-or-later
/* The GDE engine on ConnectX-5 on: a cyclic RQ: KNOD_PERSIST_FMT_MLX5_CX5. */
#include "gde.h"
#include "nic_mlx5.h"

#define GDE_FN(f)	cfn_##f##_mlx5_cx5
#include "gde_engine.h"
