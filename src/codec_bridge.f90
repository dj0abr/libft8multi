! SPDX-License-Identifier: GPL-3.0-only
module libft8multi_codec_bridge
  use iso_c_binding
  use ft8_decode, only: ft8_decoder
  use ft4_decode, only: ft4_decoder
  use packjt77, only: rx_mycall => mycall13, rx_peer => dxcall13, save_hash_call
  use libft8multi_tx_packjt77, only: mycall13, dxcall13, packtext77
  implicit none
  private
  public :: libft8multi_decode_pass, libft8multi_render

  abstract interface
    subroutine on_result(message, length, snr, dt, freq, sync, quality, ap, free_text, context) bind(C)
      import c_char, c_int, c_float, c_bool, c_ptr
      character(c_char), intent(in) :: message(*)
      integer(c_int), value :: length, snr, ap
      real(c_float), value :: dt, freq, sync, quality
      logical(c_bool), value :: free_text
      type(c_ptr), value :: context
    end subroutine
  end interface
  procedure(on_result), pointer :: sink => null()
  type(c_ptr) :: sink_context
contains
  subroutine libft8multi_decode_pass(mode, samples, phase, utc, low, high, depth, progress, &
      rx, tx, own, peer, use_ap, callback, context) bind(C)
    integer(c_int16_t), intent(in) :: samples(180000)
    integer(c_int), value :: mode, phase, utc, low, high, depth, progress, rx, tx, use_ap
    character(c_char), intent(in) :: own(12), peer(12)
    type(c_funptr), value :: callback
    type(c_ptr), value :: context
    type(ft8_decoder) :: eight
    type(ft4_decoder) :: four
    integer :: i, nfa, nfb, npatience, nthreads, hash10, hash12, hash22
    logical :: newdat, try_a8
    logical(kind=1) :: diskdata
    character(len=12) :: mycall, hiscall
    common /patience/ npatience, nthreads

    call c_f_procpointer(callback, sink)
    sink_context = context
    npatience = 0
    nthreads = 1
    ! C++ supplies a deadline against a monotonic clock for live passes.
    diskdata = .true.
    do i = 1, 12
      mycall(i:i) = own(i)
      hiscall(i:i) = peer(i)
    enddo
    rx_mycall = mycall
    rx_peer = hiscall
    ! A call selected in the UI is also valid context before it has been heard.
    if (len_trim(rx_peer) >= 3) call save_hash_call(rx_peer, hash10, hash12, hash22)
    nfa = low
    nfb = high
    if (mode == 4) then
      call four%decode(receive4, samples(1:72576), progress, rx, nfa, nfb, depth, .false., 0, mycall, hiscall, use_ap /= 0)
    else
      newdat = .true.
      try_a8 = .false.
      call eight%decode(receive8, samples, progress, rx, tx, newdat, utc, nfa, nfb, &
        phase, depth, 0.0, 0, .false., use_ap /= 0, try_a8, .false., 50, &
        mycall, hiscall, '      ', diskdata)
    endif
    nullify(sink)
  end subroutine

  subroutine receive8(this, sync, snr, dt, freq, decoded, nap, qual, free_text)
    class(ft8_decoder), intent(inout) :: this
    real, intent(in) :: sync, dt, freq, qual
    integer, intent(in) :: snr, nap
    character(len=37), intent(in) :: decoded
    logical, intent(in) :: free_text
    call publish(sync, snr, dt, freq, decoded, nap, qual, free_text)
  end subroutine

  subroutine receive4(this, sync, snr, dt, freq, decoded, nap, qual, free_text)
    class(ft4_decoder), intent(inout) :: this
    real, intent(in) :: sync, dt, freq, qual
    integer, intent(in) :: snr, nap
    character(len=37), intent(in) :: decoded
    logical, intent(in) :: free_text
    call publish(sync, snr, dt, freq, decoded, nap, qual, free_text)
  end subroutine

  subroutine publish(sync, snr, dt, freq, decoded, nap, qual, free_text)
    real, intent(in) :: sync, dt, freq, qual
    integer, intent(in) :: snr, nap
    character(len=37), intent(in) :: decoded
    logical, intent(in) :: free_text
    character(c_char) :: message(37)
    integer :: i, n
    n = len_trim(decoded)
    do i = 1, n
      message(i) = decoded(i:i)
    enddo
    call sink(message, int(n,c_int), int(snr,c_int), dt, freq, sync, qual, int(nap,c_int), logical(free_text,c_bool), sink_context)
  end subroutine

  subroutine libft8multi_render(mode, text, own, peer, freq, samples, count, decoded, free_text) bind(C)
    integer(c_int), value :: mode, count
    logical(c_bool), value :: free_text
    real(c_float), value :: freq
    character(c_char), intent(in) :: text(37), own(12), peer(12)
    real(c_float), intent(out) :: samples(count)
    character(c_char), intent(out) :: decoded(37)
    character(len=37) :: msg, sent
    character(len=77) :: c77
    integer(c_int8_t) :: bits(77)
    integer :: tones(103), i, i3, n3
    complex(c_float_complex) :: unused(1)

    mycall13 = ' '
    dxcall13 = ' '
    do i = 1, 12
      mycall13(i:i) = own(i)
      dxcall13(i:i) = peer(i)
    enddo
    do i = 1, 37
      msg(i:i) = text(i)
    enddo
    if (free_text) then
      call packtext77(msg(1:13), c77(1:71))
      c77(72:77) = '000000'
      read(c77, '(77i1)') bits
      sent = msg
    endif
    if (mode == 4) then
      if (free_text) then
        call libft8multi_tx_get_ft4_tones_from_77bits(bits, tones)
      else
        call libft8multi_tx_genft4(msg, 0, sent, bits, tones)
      endif
      call libft8multi_tx_gen_ft4wave(tones, 103, 576, 12000.0, freq, unused, samples, 0, count)
    else
      if (free_text) then
        call libft8multi_tx_get_ft8_tones_from_77bits(bits, tones)
      else
        call libft8multi_tx_genft8(msg, i3, n3, sent, bits, tones)
      endif
      call libft8multi_tx_gen_ft8wave(tones, 79, 1920, 2.0, 12000.0, freq, unused, samples, 0, count)
    endif
    do i = 1, 37
      decoded(i) = sent(i:i)
    enddo
  end subroutine
end module

