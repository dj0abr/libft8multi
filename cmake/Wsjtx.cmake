# Generated copies keep the upstream originals and their checksums intact.
set(upstream "${CMAKE_CURRENT_SOURCE_DIR}/vendor/wsjtx/lib")
set(generated "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${generated}" "${CMAKE_CURRENT_BINARY_DIR}/modules")
function(import_wsjtx path output)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${upstream}/${path}")
  file(READ "${upstream}/${path}" source)
  set(${output} "${source}" PARENT_SCOPE)
endfunction()
function(write_wsjtx name input_name)
  file(CONFIGURE OUTPUT "${generated}/${name}.f90" CONTENT "${${input_name}}" @ONLY)
  list(APPEND WSJTX_GENERATED "${generated}/${name}.f90")
  set(WSJTX_GENERATED "${WSJTX_GENERATED}" PARENT_SCOPE)
endfunction()

# Expose the actual payload type so a free-text message that looks like a
# QSO message cannot trigger the automatic sequencer.
import_wsjtx(ft8/ft8b.f90 source)
string(REPLACE "     msg37,xsnr,itone)" "     msg37,xsnr,itone,free_text)" source "${source}")
string(REPLACE "  logical first,newdat,lsubtract,lapon,lapcqonly,nagain,unpk77_success"
  "  logical first,newdat,lsubtract,lapon,lapcqonly,nagain,unpk77_success\n  logical, intent(out) :: free_text" source "${source}")
string(REPLACE "     nbadcrc=0" "     nbadcrc=0\n     free_text=i3.eq.0 .and. n3.eq.0" source "${source}")
list(REMOVE_ITEM WSJTX_SOURCES vendor/wsjtx/lib/ft8/ft8b.f90)
write_wsjtx(rx_ft8b source)

import_wsjtx(ft8_decode.f90 source)
string(REPLACE "subroutine ft8_decode_callback (this,sync,snr,dt,freq,decoded,nap,qual)"
  "subroutine ft8_decode_callback (this,sync,snr,dt,freq,decoded,nap,qual,free_text)" source "${source}")
string(REPLACE "real, intent(in) :: qual" "logical, intent(in) :: free_text\n       real, intent(in) :: qual" source "${source}")
string(REPLACE "    logical la8" "    logical la8, free_text, text_flags(MAX_EARLY)" source "${source}")
string(REPLACE "         allmessages\n" "         allmessages,text_flags\n" source "${source}")
string(REPLACE "nbadcrc,iappass,msg37,xsnr,itone)" "nbadcrc,iappass,msg37,xsnr,itone,free_text)" source "${source}")
string(REPLACE "if(msg37.eq.allmessages(id)) ldupe=.true."
  "if(msg37.eq.allmessages(id) .and. (free_text .eqv. text_flags(id))) ldupe=.true." source "${source}")
string(REPLACE "              allmessages(ndecodes)=msg37"
  "              allmessages(ndecodes)=msg37\n              text_flags(ndecodes)=free_text" source "${source}")
string(REPLACE "call this%callback(sync,nsnr,xdt,f1,msg37,iaptype,qual)"
  "call this%callback(sync,nsnr,xdt,f1,msg37,iaptype,qual,.false.)" source "${source}")
string(REPLACE "if(emedelay.ne.0) xdt=xdt+2.0\n              call this%callback(sync,nsnr,xdt,f1,msg37,iaptype,qual,.false.)\n              call ft8_a7_save"
  "if(emedelay.ne.0) xdt=xdt+2.0\n              call this%callback(sync,nsnr,xdt,f1,msg37,iaptype,qual,free_text)\n              if(.not.free_text) call ft8_a7_save" source "${source}")
string(REPLACE "call this%callback(sync,nsnr,xdt,fbest,msg37,iaptype,qual)"
  "call this%callback(sync,nsnr,xdt,fbest,msg37,iaptype,qual,.false.)" source "${source}")
string(REPLACE "    use shmem, only: shmem_lock, shmem_unlock"
  "    use libft8multi_budget, only: codec_should_stop" source "${source}")
# If no early candidate succeeded, the full pass needs the newly arrived tail too.
string(REPLACE "if(ndepth.eq.1 .and. nzhsym.eq.50) then"
  "if((ndepth.eq.1 .or. ndec_early.eq.0) .and. nzhsym.eq.50) then" source "${source}")
string(REPLACE "if(.not.ldiskdat .and. tseq.ge.14.3d0)"
  "if(codec_should_stop() .or. (.not.ldiskdat .and. tseq.ge.14.3d0))" source "${source}")
string(REPLACE "do icand=1,ncand" "do icand=1,ncand\n        if(codec_should_stop()) go to 810" source "${source}")
string(REPLACE "800 ndec_early=0" "800 continue\n810 ndec_early=0" source "${source}")
string(REPLACE "900 continue" "900 continue\n   if(codec_should_stop()) return" source "${source}")
string(REPLACE "do i=1,ndec(jseq,0)" "do i=1,ndec(jseq,0)\n         if(codec_should_stop()) return" source "${source}")
write_wsjtx(ft8_decode source)

import_wsjtx(ft4_decode.f90 source)
string(REPLACE "subroutine ft4_decode_callback (this,sync,snr,dt,freq,decoded,nap,qual)"
  "subroutine ft4_decode_callback (this,sync,snr,dt,freq,decoded,nap,qual,free_text)" source "${source}")
string(REPLACE "real, intent(in) :: qual" "logical, intent(in) :: free_text\n         real, intent(in) :: qual" source "${source}")
string(REPLACE "      character*37 decodes(100)" "      character*37 decodes(100)\n      logical free_text, text_flags(100)" source "${source}")
string(REPLACE "                     idupe=0" "                     free_text=c77(72:77).eq.'000000'\n                     idupe=0" source "${source}")
string(REPLACE "if(decodes(i).eq.message) idupe=1"
  "if(decodes(i).eq.message .and. (free_text .eqv. text_flags(i))) idupe=1" source "${source}")
string(REPLACE "                     if(idupe.eq.1) exit" "                     if(idupe.eq.1 .or. ndecodes.ge.size(decodes)) exit" source "${source}")
string(REPLACE "                     decodes(ndecodes)=message" "                     decodes(ndecodes)=message\n                     text_flags(ndecodes)=free_text" source "${source}")
string(REPLACE "call this%callback(smax,nsnr,xdt,f1,message,iaptype,qual)"
  "call this%callback(smax,nsnr,xdt,f1,message,iaptype,qual,free_text)" source "${source}")
string(REPLACE "      use packjt77" "      use packjt77\n      use libft8multi_budget, only: codec_should_stop" source "${source}")
string(REPLACE "lapcqonly,ncontest,mycall,hiscall)" "lapcqonly,ncontest,mycall,hiscall,allow_ap)" source "${source}")
string(REPLACE "logical, intent(in) :: lapcqonly" "logical, intent(in) :: lapcqonly, allow_ap" source "${source}")
string(REPLACE "if(ndepth.eq.1) npasses=3" "if(ndepth.eq.1 .or. .not.allow_ap) npasses=3" source "${source}")
# The unused, uninitialized date fields belong to the application layer.
string(REPLACE "      hhmmss=cdatetime0(8:13)" "" source "${source}")
string(REGEX REPLACE "(do icand=1,ncand)" "\\1\n            if(codec_should_stop()) return" source "${source}")
# While waiting for the acknowledgment, try the RRR payload after RR73.
string(REPLACE "nappasses(3)=2" "nappasses(3)=3" source "${source}")
string(REPLACE "naptypes(3,1:4)=(/3,6,0,0/)" "naptypes(3,1:4)=(/3,6,4,0/)" source "${source}")
string(REPLACE "                           if(iaptype.eq.6) llrd(1:77)=apmag*apbits(1:77)"
  [=[                           if(iaptype.eq.4) then
                              llrd(1:58)=apmag*apbits(1:58)
                              llrd(59:77)=apmag*mrrr
                           endif
                           if(iaptype.eq.6) llrd(1:77)=apmag*apbits(1:77)]=] source "${source}")
write_wsjtx(ft4_decode source)

# TX uses distinct copies of routines with Fortran SAVE/module state. A long RX
# pass can continue while C++ constructs the response and its waveform.
import_wsjtx(packjt.f90 source)
string(REPLACE "module packjt" "module libft8multi_tx_packjt" source "${source}")
write_wsjtx(tx_packjt source)
import_wsjtx(77bit/packjt77.f90 source)
# Remember empty context too, so an offline decode between live sessions
# does not leave the same own callsign disabled on the next live pass.
string(REPLACE "       mycall13_0=mycall13\n" "" source "${source}")
string(REPLACE "  if(mycall13.ne.mycall13_0) then"
  "  if(mycall13.ne.mycall13_0) then\n    mycall13_0=mycall13" source "${source}")
string(REPLACE "      dxcall13_0=dxcall13\n" "" source "${source}")
string(REPLACE "  if(dxcall13.ne.dxcall13_0) then"
  "  if(dxcall13.ne.dxcall13_0) then\n    dxcall13_0=dxcall13\n    dxcall13_set=.false." source "${source}")
list(REMOVE_ITEM WSJTX_SOURCES vendor/wsjtx/lib/77bit/packjt77.f90)
write_wsjtx(rx_packjt77 source)
string(REPLACE "module packjt77" "module libft8multi_tx_packjt77" source "${source}")
string(REPLACE "use packjt" "use libft8multi_tx_packjt" source "${source}")
string(REPLACE "callok" "libft8multi_tx_callok" source "${source}")
write_wsjtx(tx_packjt77 source)
foreach(path IN ITEMS ft8/genft8 ft8/gen_ft8wave ft8/encode174_91 ft4/genft4 ft4/gen_ft4wave)
  import_wsjtx("${path}.f90" source)
  get_filename_component(name "${path}" NAME)
  set(symbols ${name} get_ft8_tones_from_77bits get_ft4_tones_from_77bits encode174_91 packjt77)
  list(REMOVE_DUPLICATES symbols)
  foreach(symbol IN LISTS symbols)
    string(REPLACE "${symbol}" "libft8multi_tx_${symbol}" source "${source}")
  endforeach()
  write_wsjtx("tx_${name}" source)
endforeach()

