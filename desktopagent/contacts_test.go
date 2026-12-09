// SPDX-License-Identifier: Apache-2.0
package desktopagent

import (
	"strings"
	"testing"
)

func TestParseContactExportWholeFile(t *testing.T) {
	const export = "# synthetic\r\n甲行丙\tjia hang bing\tGoogle\r\n甲行丙\tjia xing bing\tiCloud\r\n吕甲\tlv jia\tGoogle"
	readings, err := parseContactExport(strings.NewReader(export))
	if err != nil || len(readings) != 3 || readings[1].Pinyin != "jia xing bing" || readings[2].Pinyin != "lv jia" {
		t.Fatalf("parse synthetic export: rows=%d, error=%v", len(readings), err)
	}
	for _, invalid := range []string{
		"甲行丙\tjia hang bing\tGoogle",
		export + "\n甲行丙\tjia xing\tGoogle",
		export + "\n甲行丙\tjia xing bing\tinvalid",
		export + "\n甲行丙\tjía xing bing\tGoogle",
	} {
		rows, err := parseContactExport(strings.NewReader(invalid))
		if err == nil || rows != nil || strings.Contains(err.Error(), "甲行丙") {
			t.Fatal("invalid export returned rows or exposed text")
		}
	}
}
