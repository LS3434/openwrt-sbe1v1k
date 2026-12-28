// SPDX-License-Identifier: GPL-2.0-or-later
//
// Counts the flows in the hardware table of the Qualcomm PPE. The addresses in
// the debugfs file stay on the router, only the numbers are returned.

'use strict';

import { open, readfile } from 'fs';

const FLOWS = '/sys/kernel/debug/ppe/flows';
const COMPATIBLE = '/sys/firmware/devicetree/base/compatible';

const methods = {
	getFlows: {
		call: function() {
			const fd = open(FLOWS, 'r');

			// No PPE, or its driver is not loaded.
			if (!fd)
				return { available: false };

			// Table sizes of the PPE driver, struct ppe_variant.
			const small = index(readfile(COMPATIBLE) || '', 'qcom,ipq5332') >= 0;
			const res = {
				available: true,
				bound: false,
				ipv4: 0,
				ipv6: 0,
				size: small ? 2048 : 4096
			};

			for (let line = fd.read('line'); length(line); line = fd.read('line')) {
				if (index(line, 'bound:') == 0)
					res.bound = (index(line, 'bound:1') == 0);
				else if (index(line, ' -> ') > 0 && index(line, ' valid:1 ') > 0)
					res[ord(line) == ord('[') ? 'ipv6' : 'ipv4']++;
			}

			fd.close();

			return res;
		}
	}
};

return { 'luci.ppe-status': methods };
