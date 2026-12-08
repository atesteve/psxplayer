// SPDX-FileCopyrightText: 2026 Aitor Esteve Alvarado
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include "channel-mapper.h"
#include "psxemu/core/r3000.h"

#include <memory>

class GenericMapper {
public:
    static std::unique_ptr<ChannelMapper> get(R3000* emu);
};
