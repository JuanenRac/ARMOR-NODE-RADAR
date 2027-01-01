// ARMOR-NODE-RADAR - a change to the panel users is made only when it can be written to flash. Pure: tested on a computer.
// Copyright (C) 2026 JuanenRac (Electro Hobby 3D) <electrohobby3d@gmail.com>. GPL-3.0-or-later.
//
// A user that was removed, or a password that was changed, must not come back after a restart because the flash refused the write. So the change is tried, written, and taken back when the
// writing fails: the answer then is kStorage and the users are as they were.
#pragma once
#include "auth.hpp"

namespace armor::auth {

template <typename Change, typename Persist>
inline Result commit(UserStore& users, Change&& change, Persist&& persist) {
  const UserStore before = users;
  const Result result = change(users);
  if (result == Result::kOk && !persist()) {
    users = before;
    return Result::kStorage;
  }
  return result;
}

}  // namespace armor::auth
