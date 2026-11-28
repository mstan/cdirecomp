/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#pragma once
#include "player_config.h"
#include "recomp_launcher.h"
/* Optional launcher integration only; runtime targets do not include this. */
void cdi_launcher_settings_from_config(RecompLauncherCSettings *,const CdiPlayerConfig *);
void cdi_launcher_settings_to_config(CdiPlayerConfig *,const RecompLauncherCSettings *);
