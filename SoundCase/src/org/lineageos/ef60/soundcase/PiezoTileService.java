/*
 * Sound case for the ef60: stock SystemUI quick setting "Vibrating speaker" (EasySetting +
 * PiezoEnabler) as a quick settings tile. The stock button is only shown while a case is
 * attached: the tile is unavailable otherwise. Its state is the saved choice (PiezoEnabler reads
 * it with the default "0"), a tap sends the stock broadcast to the receiver that switches.
 * SPDX-License-Identifier: Apache-2.0
 */
package org.lineageos.ef60.soundcase;

import android.content.Intent;
import android.service.quicksettings.Tile;
import android.service.quicksettings.TileService;

public class PiezoTileService extends TileService {
    private boolean getEnabled() {
        return "1".equals(SoundCase.getValue(this, SoundCase.KEY_USE_PIEZO, "0"));
    }

    private void refresh() {
        final Tile tile = getQsTile();

        if (tile == null) {
            return;
        }
        if (!SoundCase.getPiezoSpkState()) {
            tile.setState(Tile.STATE_UNAVAILABLE);
        } else {
            tile.setState(getEnabled() ? Tile.STATE_ACTIVE : Tile.STATE_INACTIVE);
        }
        tile.updateTile();
    }

    @Override
    public void onStartListening() {
        super.onStartListening();
        refresh();
    }

    @Override
    public void onClick() {
        super.onClick();
        if (!SoundCase.getPiezoSpkState()) {
            refresh();
            return;
        }
        // stock PiezoEnabler.setEnabled()
        final Intent intent = new Intent(SoundCase.ACTION_PIEZO_SERVICE);
        intent.putExtra(SoundCase.EXTRA_SET_PIEZO, !getEnabled());
        intent.setPackage(getPackageName());
        sendBroadcast(intent);
    }
}
