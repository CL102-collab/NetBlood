/* MinGW puts GCC exception metadata in .text by default. Keep the data in a
   non-executable PE section so the Pentium III audit disassembles only code. */
SECTIONS
{
  .gcc_exc ALIGN(__section_alignment__) (READONLY) :
  {
    *(.gcc_except_table .gcc_except_table.*)
  }
}
INSERT AFTER .rdata;
