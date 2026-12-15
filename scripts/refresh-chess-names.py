#!/usr/bin/env python3
"""Rebuild chess_names.csv from public Arknights gamedata (zh_CN).

The plugin does NOT need this file: display names come from an embedded table
(43 ids). chess_names.csv is an optional override — drop it next to the
framework exe (same folder as sx_cmd.txt) and it takes precedence.

Use it when a new game version adds / renumbers chess pieces.

Inputs (download into one folder first, e.g. %TEMP%\\akdata):

    character_table.json
    activity_table.json

from:
    https://github.com/Kengxxiao/ArknightsGameData/tree/master/zh_CN/gamedata/excel

Source tables, in order of preference:
    activity.AUTOCHESS.act3autochess.V3_1_1   (newest auto-chess version)
    activity.AUTOCHESS.act3autochess.V3_1

    charShopChessDatas / trapShopChessDatas  -> chessId -> charId
    charChessDataDict  / trapChessDataDict   -> identifier / upgradeChessId / bonds
    character_table.json[charId].name        -> display name

Usage:
    python refresh-chess-names.py [gamedata_dir] [output_csv]

Defaults: gamedata_dir = %TEMP%\\akdata, output_csv = gamedata_dir\\chess_names.csv
"""
import csv
import json
import os
import sys
import tempfile


def load(path):
    with open(path, encoding='utf-8') as handle:
        return json.load(handle)


def main():
    tmp = os.path.join(tempfile.gettempdir(), 'akdata')
    gamedata_dir = sys.argv[1] if len(sys.argv) > 1 else tmp
    out_path = sys.argv[2] if len(sys.argv) > 2 else os.path.join(gamedata_dir, 'chess_names.csv')

    act = load(os.path.join(gamedata_dir, 'activity_table.json'))
    chr_tbl = load(os.path.join(gamedata_dir, 'character_table.json'))

    auto = act['activity']['AUTOCHESS']['act3autochess']
    version = 'V3_1_1' if 'V3_1_1' in auto else 'V3_1'
    v = auto[version]
    print('using', version)

    char_shop = v['charShopChessDatas']
    trap_shop = v['trapShopChessDatas']
    char_data = v['charChessDataDict']
    trap_data = v['trapChessDataDict']

    # chessId -> charId. The shop tables carry charId for the base piece; the
    # golden (_b) shares it. Trap entries carry charId inline (item side).
    char_id_of = {}
    for table in (char_shop, trap_shop):
        for cid, entry in table.items():
            char_id = entry.get('charId')
            if not char_id:
                continue
            char_id_of[cid] = char_id
            golden = entry.get('goldenChessId')
            if golden:
                char_id_of.setdefault(golden, char_id)

    def name_of(char_id):
        if not char_id:
            return ''
        return (chr_tbl.get(char_id) or {}).get('name', '') or ''

    rows = {}

    def add(cid, kind, data):
        char_id = char_id_of.get(cid) or data.get('charId') or ''
        rows[cid] = {
            'chessId': cid,
            'kind': kind,
            'name': name_of(char_id),
            'charId': char_id,
            'price': data.get('purchasePrice', ''),
            'itemType': data.get('itemType', '') or '',
            'giveBondId': '|'.join(data.get('bondIds') or []),
            'upgradeChess': data.get('upgradeChessId', '') or '',
            'identifier': data.get('identifier', ''),
        }

    for cid, data in char_data.items():
        add(cid, 'char', data)
    for cid, data in trap_data.items():
        add(cid, 'item', data)

    # keep rows the current gamedata no longer lists (DIY pieces and friends)
    if os.path.exists(out_path):
        with open(out_path, encoding='utf-8-sig') as handle:
            for row in csv.DictReader(handle):
                if row['chessId'] not in rows:
                    rows[row['chessId']] = {key: row.get(key, '') for key in
                                            ('chessId', 'kind', 'name', 'charId', 'price',
                                             'itemType', 'giveBondId', 'upgradeChess',
                                             'identifier')}

    fields = ['chessId', 'kind', 'name', 'charId', 'price', 'itemType', 'giveBondId',
              'upgradeChess', 'identifier']
    ordered = sorted(rows.values(), key=lambda r: (r['kind'], r['chessId']))
    with open(out_path, 'w', encoding='utf-8-sig', newline='') as handle:
        writer = csv.DictWriter(handle, fieldnames=fields, quoting=csv.QUOTE_ALL)
        writer.writeheader()
        writer.writerows(ordered)

    named = sum(1 for r in ordered if r['name'])
    print('rows=%d named=%d -> %s' % (len(ordered), named, out_path))


if __name__ == '__main__':
    main()
