arm_system_ss.add(when: [hvf, 'CONFIG_HVF'], if_true: files(
  'emulate.c',
  'hvf.c',
))
if get_option('hvf_private')
  arm_system_ss.add(when: [hvf, 'CONFIG_HVF'], if_true: files('hvf-private.c'))
endif
