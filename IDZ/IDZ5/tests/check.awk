# Проверяем каждый снимок, а не только сообщение об успехе.
/^VIEW / {
    if (NF != 10 || length($10) != $2 * $3 || $4 < last || $4 > $5) exit 1
    if ($6 >= 0 && $6 == $8) exit 1
    for (i = 6; i <= 8; i += 2)
        if ($i < -1 || $i >= length($10) || ($i >= 0 && substr($10, $i + 1, 1) == "#")) exit 1
    map = $10
    if (gsub(/[+]/, "", map) != $4) exit 1
    last = $4
    frames++
}
/закончил обработку/ {
    if (done[$NF]++) exit 1
    count++
}
END { if (!frames || count != last) exit 1 }
