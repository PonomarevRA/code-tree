contract Meter {
    uint public count;
    event Changed(uint value);

    function tick() external {
        count = count + 1;
        emit Changed(count);
    }
}
