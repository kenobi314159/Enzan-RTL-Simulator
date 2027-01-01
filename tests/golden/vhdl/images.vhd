-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- What std.textio's write makes of a value of each type it takes, justified and in a field, with a
-- time's unit and a real's digits; and 'image and to_string of reals and times, in messages, in
-- strings written and in constants. As GHDL 4.1 writes them.

use std.textio.all;

entity stage is
  generic (name : string := "ratio " & real'image(2.5 / 100.0));
end entity;

architecture test of stage is
begin
  process
  begin
    report name & " " & integer'image(name'length);
    wait;
  end process;
end architecture;

use std.textio.all;

entity tb is
end entity;

architecture test of tb is
begin
  u : entity work.stage;

  process
    variable l : line;
    variable half : real := 1.5;
    variable tenth : real := 0.1;
    variable third : real := 1.0 / 3.0;
    variable count : integer := 12;
    variable flag : boolean := true;
    variable bits : bit_vector(3 downto 0) := "1010";
    variable none : bit_vector(0 downto 1);

    procedure show(text : string) is
    begin
      report text & " (" & integer'image(text'length) & ")";
    end procedure;
  begin
    wait for 12500 ps;

    -- Times, exactly, in ns unless told otherwise.
    write(l, now);
    writeline(output, l);
    write(l, now, right, 20, us);
    write(l, now, left, 12, ps);
    write(l, string'("|"));
    writeline(output, l);
    write(l, 1 hr);
    write(l, ' ');
    write(l, 1 fs);
    write(l, ' ');
    write(l, 0 ns, unit => ms);
    write(l, ' ');
    write(l, -1500 ps);
    writeline(output, l);
    write(l, 12345678 fs, unit => ps);
    write(l, ' ');
    write(l, 1 us, unit => ms);
    write(l, ' ');
    write(l, 3661 sec, unit => hr);
    writeline(output, l);

    -- Reals.
    write(l, half);
    write(l, tenth, right, 12, 3);
    write(l, ' ');
    write(l, third);
    write(l, ' ');
    write(l, -12345.678e-10);
    write(l, ' ');
    write(l, third, digits => 2);
    writeline(output, l);

    -- Enumerations and vectors of bits.
    write(l, flag);
    write(l, not flag, right, 7);
    write(l, bits(3));
    write(l, bits, right, 6);
    write(l, none, right, 2);
    write(l, bits, left, 6);
    write(l, string'("|"));
    writeline(output, l);

    -- Strings made of images.
    write(l, "There were " & integer'image(count) & " results, " & real'image(half) & lf);
    write(l, "and " & to_string(now, ns) & " passed", right, 20);
    writeline(output, l);
    write(l, string'("rate " & to_string(third * 100.0, "%3.2f") & "% of " & to_string(count)));
    writeline(output, l);

    report real'image(half) & " " & real'image(tenth) & " " & real'image(-third * 1.0e20) & " "
           & real'image(half - half) & " " & real'image(123456.0 * half);
    report to_string(tenth) & " " & to_string(half, 3) & " " & to_string(now, us);
    show(real'image(third));
    show("at " & to_string(now, ps));
    report "PASS images";
    wait;
  end process;
end architecture;
