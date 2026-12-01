! SPDX-License-Identifier: GPL-3.0-only
module libft8multi_budget
  use iso_c_binding, only: c_bool
  implicit none
  interface
    logical(c_bool) function codec_should_stop() bind(C, name="libft8multi_codec_should_stop")
      import c_bool
    end function
  end interface
end module

