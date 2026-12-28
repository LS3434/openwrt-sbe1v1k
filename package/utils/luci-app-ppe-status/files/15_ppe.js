'use strict';
'require baseclass';
'require rpc';

var callGetFlows = rpc.declare({
	object: 'luci.ppe-status',
	method: 'getFlows'
});

function progressbar(value, max) {
	var pc = Math.floor((100 / max) * value);

	return E('div', {
		'class': 'cbi-progressbar',
		'title': '%d / %d (%d%%)'.format(value, max, pc)
	}, E('div', { 'style': 'width:%.2f%%'.format(pc) }));
}

return baseclass.extend({
	title: _('Hardware Offload'),

	load: function() {
		return L.resolveDefault(callGetFlows(), {});
	},

	render: function(ppe) {
		/* Without content the section stays hidden. */
		if (!ppe || !ppe.available)
			return null;

		var fields = ppe.bound ? [
			_('Flows in hardware'), progressbar(ppe.ipv4 + ppe.ipv6, ppe.size),
			_('IPv4'), String(ppe.ipv4),
			_('IPv6'), String(ppe.ipv6)
		] : [
			_('Status'), _('Off')
		];

		var table = E('table', { 'class': 'table' });

		for (var i = 0; i < fields.length; i += 2) {
			table.appendChild(E('tr', { 'class': 'tr' }, [
				E('td', { 'class': 'td left', 'width': '33%' }, [ fields[i] ]),
				E('td', { 'class': 'td left' }, [ fields[i + 1] ])
			]));
		}

		return table;
	}
});
