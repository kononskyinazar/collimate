# Internal consistency of an itchbook_dump snapshot: L totals vs R rows, ranks, Z counts.
BEGIN { FS = "\t" }
$1 == "L" { k = $2 " " $3 " " $4 " " $5; Lq[k] = $6; Lo[k] = $7; lv[$2 " " $3]++; lo[$2 " " $3] += $7 }
$1 == "R" { k = $2 " " $3 " " $4 " " $5; rq[k] += $8; rn[k]++; if ($6 != rn[k] - 1) bad++ }
$1 == "Z" { z[$2 " " $3] = $4 " " $5 }
END {
  for (k in Lq) { if (!(k in rq) || Lq[k] != rq[k] || Lo[k] != rn[k]) bad++; n++ }
  for (k in rq) if (!(k in Lq)) bad++
  for (k in lv) if (!(k in z)) bad++
  for (k in z) { split(z[k], a, " "); if (a[1] != lv[k] || a[2] != lo[k]) bad++; m++ }
  print "levels checked", n, "symbol-cuts checked", m, "mismatches", bad + 0
  exit (bad != 0)
}
